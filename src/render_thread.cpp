#include "render_thread.h"

#include "census.h"
#include "crash_report.h"
#include "gl_marshal.h"
#include "logger.h"
#include "rtti.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#pragma comment(lib, "Synchronization.lib")

namespace atdd::render_thread {
namespace {

using SdlGlMakeCurrent = int(__cdecl*)(void* window, void* context);
using SdlGlCreateContext = void*(__cdecl*)(void* window);
using SdlCreateWindow = void*(__cdecl*)(const char* title, int x, int y, int w, int h,
                                        std::uint32_t flags);
using SdlDestroyWindow = void(__cdecl*)(void* window);
SdlCreateWindow g_createWindow = nullptr;
SdlDestroyWindow g_destroyWindow = nullptr;
bool g_hiddenUploadWindow = true;
void* g_uploadWindow = nullptr; // the upload context's own drawable (or the game window)
using SdlGlDeleteContext = void(__cdecl*)(void* context);
using SdlGlSetAttribute = int(__cdecl*)(int attribute, int value);
using SdlGlGetCurrentContext = void*(__cdecl*)();
using SdlGlGetCurrentWindow = void*(__cdecl*)();
using SdlGetError = const char*(__cdecl*)();
using GlVoid = void(__stdcall*)();
using GlFenceSync = void*(__stdcall*)(unsigned int condition, unsigned int flags);
using GlDeleteSync = void(__stdcall*)(void* sync);
using GlWaitSync = void(__stdcall*)(void* sync, unsigned int flags, unsigned long long timeout);
using GlClientWaitSync = unsigned int(__stdcall*)(void* sync, unsigned int flags,
                                                  unsigned long long timeout);
constexpr unsigned int kGlAlreadySignaled = 0x911A;
constexpr unsigned int kGlConditionSatisfied = 0x911C;

constexpr int kSdlGlShareWithCurrentContext = 22;
constexpr unsigned int kGlSyncGpuCommandsComplete = 0x9117;
constexpr std::size_t kSlots = 99;
constexpr std::size_t kThunkSize = 10;

// GL-layer slots the main thread may call while the render thread owns the
// game's context: queries without GL or with context-independent GL, SDL
// window calls, the resource factories (their GL work happens on the upload
// context), FlushRendering (glFlush on the upload context) and SwapBuffers
// (its SDL_GL_SwapWindow is handed over by the import hook).
constexpr std::array<std::uint8_t, 22> kAllowed = {
    2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, // caps, window, screen
    17, 18,                                            // gamma (SDL)
    19, 20, 21, 22, 23,                                // font, program, shader, texture, VB
    31, 33,                                            // FlushRendering, SwapBuffers
};

SdlGlMakeCurrent g_makeCurrent = nullptr;
SdlGlCreateContext g_createContext = nullptr;
SdlGlDeleteContext g_deleteContext = nullptr;
SdlGlSetAttribute g_setAttribute = nullptr;
SdlGlGetCurrentContext g_getCurrentContext = nullptr;
SdlGlGetCurrentWindow g_getCurrentWindow = nullptr;
SdlGetError g_getError = nullptr;
GlVoid g_glFinish = nullptr;
GlVoid g_glFlush = nullptr;
void** g_glewFenceSync = nullptr;   // GLEW variables: read after glewInit
void** g_glewWaitSync = nullptr;
void** g_glewDeleteSync = nullptr;
void** g_glewClientWaitSync = nullptr;
std::uint32_t g_fenceTimeouts = 0;
std::atomic<std::int64_t> g_fenceWaitQpc{0}; // summed until taken (frame trace)
// [RenderThread] UploadSync: 0 a fence for every job, waited on the CPU; 1 a
// fence only when the main thread called GL since the last one, CPU wait;
// 2 as 1, but the GPU waits (glWaitSync), so the render thread never blocks
// on the GPU here. A CPU wait also waits for the GPU's queued work.
unsigned int g_uploadSync = 2;
std::uint32_t g_fencesCreated = 0;
std::uint32_t g_fencesSkipped = 0;

// Main thread: a fence for the main thread's uploads, when one is needed.
void* MakeUploadFence() noexcept {
    if (*g_glewFenceSync == nullptr) return nullptr;
    if (g_uploadSync != 0 && !gl_marshal::TakeMainCalledGl()) {
        ++g_fencesSkipped;
        return nullptr;
    }
    void* fence = reinterpret_cast<GlFenceSync>(*g_glewFenceSync)(kGlSyncGpuCommandsComplete, 0);
    g_glFlush(); // the render context's wait needs the fence submitted
    ++g_fencesCreated;
    return fence;
}

bool g_enabled = false;
bool g_failed = false;
unsigned int g_stableFrames = 120;
DWORD g_mainThread = 0;
unsigned int g_framesSinceMove = 0; // scene frames since the context last moved

// Occlusion queries across context moves: each move bumps the generation; a
// query begun under a newer generation than it last saw gets a new GL name on
// the current thread first (cOcclusionQueryOGL::Begin, vftable slot 1).
std::atomic<std::uint32_t> g_moveGeneration{1};
using QueryBeginFn = void(__thiscall*)(void* query);
using GlGenDeleteQueries = void(__stdcall*)(int count, unsigned int* names);
QueryBeginFn g_originalQueryBegin = nullptr;
void** g_glewGenQueries = nullptr;
void** g_glewDeleteQueries = nullptr;
std::size_t g_queryIdOffset = 0;
std::uint32_t g_queriesRenamed = 0;
struct QuerySeen {
    void* query;
    std::uint32_t generation;
};
constexpr std::size_t kQueryTable = 8192; // power of two
QuerySeen g_querySeen[kQueryTable];

void __fastcall QueryBeginDetour(void* query, void*) {
    const std::uint32_t generation = g_moveGeneration.load(std::memory_order_relaxed);
    std::size_t index = (reinterpret_cast<std::uintptr_t>(query) >> 4) & (kQueryTable - 1);
    for (std::size_t probe = 0; probe < 64; ++probe, index = (index + 1) & (kQueryTable - 1)) {
        QuerySeen& seen = g_querySeen[index];
        if (seen.query != query && seen.query != nullptr) continue;
        if (seen.query == nullptr) {
            // First sight: a query made before this move-tracking began is
            // treated as current only at generation 1 (never moved yet).
            seen.query = query;
            seen.generation = 1;
        }
        if (seen.generation != generation) {
            auto* name = reinterpret_cast<unsigned int*>(static_cast<std::uint8_t*>(query) +
                                                         g_queryIdOffset);
            reinterpret_cast<GlGenDeleteQueries>(*g_glewDeleteQueries)(1, name);
            reinterpret_cast<GlGenDeleteQueries>(*g_glewGenQueries)(1, name);
            seen.generation = generation;
            ++g_queriesRenamed;
        }
        break;
    }
    g_originalQueryBegin(query);
}

bool InstallQueryRename(const HMODULE executable, std::wstring& error) {
    void* const* vtable = rtti::FindVtable(executable, "cOcclusionQueryOGL@hpl", error);
    if (vtable == nullptr) return false;
    // Begin: mov esi,ecx; mov eax,[esi+id]; ...; push GL_SAMPLES_PASSED (0x8914)
    const auto* code = static_cast<const std::uint8_t*>(vtable[1]);
    static const std::uint8_t kSamplesPassed[] = {0x68, 0x14, 0x89, 0x00, 0x00};
    bool samples = false;
    for (std::size_t at = 0; at + 5 <= 0x20; ++at) {
        if (std::memcmp(code + at, kSamplesPassed, 5) == 0) samples = true;
        if (code[at] == 0x8B && code[at + 1] == 0x46 && g_queryIdOffset == 0) {
            g_queryIdOffset = code[at + 2];
        }
    }
    if (!samples || g_queryIdOffset == 0) {
        error = L"cOcclusionQueryOGL::Begin not recognized";
        return false;
    }
    auto** entry = const_cast<void**>(vtable + 1);
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old)) return false;
    g_originalQueryBegin = reinterpret_cast<QueryBeginFn>(
        InterlockedExchangePointer(entry, reinterpret_cast<void*>(&QueryBeginDetour)));
    VirtualProtect(entry, sizeof(void*), old, &old);
    return true;
}
std::atomic<bool> g_renderOwns{false};
void* g_window = nullptr;
void* g_gameContext = nullptr;
void* g_uploadContext = nullptr;
HANDLE g_thread = nullptr;
unsigned int g_cleanFrames = 0;
bool g_dirty = false;
bool g_mainInHandover = false;

// Handover: one job at a time.
void (*g_jobFn)(void*) = nullptr;
void* g_jobArg = nullptr;
void* g_jobFence = nullptr;
std::atomic<std::uint32_t> g_posted{0};
std::atomic<std::uint32_t> g_done{0};
std::atomic<bool> g_stop{false};
std::int64_t g_spinCounts = 0;

std::array<std::uintptr_t, kSlots> g_targets{};
std::array<bool, kSlots> g_allowed{};
std::array<std::uint32_t, kSlots> g_fallbacks{};
std::uint32_t g_movesOut = 0;
std::uint32_t g_movesBack = 0;
std::uint32_t g_handovers = 0;
std::uint8_t* g_code = nullptr;

// Watchdog: what the render thread is doing, for a log line when the main
// thread has waited for it longer than three seconds.
std::atomic<std::uint32_t> g_stage{0}; // 0 idle, 1 waiting for the upload fence, 2 job
std::atomic<void (*)(void*)> g_stageJob{nullptr};
bool g_watchdogLogged = false;
void (*g_onStall)() noexcept = nullptr;

void LogStall() noexcept;

std::int64_t Now() noexcept {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

// Signalled (auto-reset) after every finished job, so the main thread can wait
// for a job and for messages sent to its windows at once.
HANDLE g_doneEvent = nullptr;
std::uint32_t g_sentMessageWakes = 0;

// Runs messages other threads sent to this thread's windows (SendMessage);
// posted messages and input stay queued for the game's own event loop.
unsigned int g_pumpWhileWaiting = 1;
std::uint32_t g_postedMessagesPumped = 0;

void ServiceSentMessages() noexcept {
    MSG message;
    if (g_pumpWhileWaiting >= 2) {
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            ++g_postedMessagesPumped;
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        return;
    }
    PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
}

void WaitFor(std::atomic<std::uint32_t>& value, const std::uint32_t target) noexcept {
    const std::int64_t start = Now();
    const std::int64_t until = start + g_spinCounts;
    // The game window belongs to the main thread. With OpenGL presented through
    // a DXGI swap chain, the driver may SendMessage to it during a present the
    // render thread makes; a main thread that only waits would deadlock that
    // present, the render thread's next query read, and itself.
    const bool windowThread = GetCurrentThreadId() == g_mainThread && g_doneEvent != nullptr &&
                              g_pumpWhileWaiting != 0;
    while (value.load(std::memory_order_acquire) != target) {
        if (!g_watchdogLogged && Now() - start > g_spinCounts * 60000) { // 3 s
            g_watchdogLogged = true;
            LogStall();
        }
        if (Now() < until) {
            YieldProcessor();
            continue;
        }
        std::uint32_t seen = value.load(std::memory_order_acquire);
        if (seen == target) break;
        if (windowThread) {
            ServiceSentMessages();
            if (value.load(std::memory_order_acquire) == target) break;
            const DWORD woke =
                MsgWaitForMultipleObjectsEx(1, &g_doneEvent, 100,
                                            g_pumpWhileWaiting >= 2 ? QS_ALLINPUT
                                                                    : QS_SENDMESSAGE,
                                            MWMO_INPUTAVAILABLE);
            if (woke == WAIT_OBJECT_0 + 1) {
                ++g_sentMessageWakes;
                ServiceSentMessages();
            }
        } else {
            WaitOnAddress(&value, &seen, sizeof(seen), 100);
        }
    }
}

DWORD WINAPI Loop(void*) {
    std::uint32_t seen = 0;
    for (;;) {
        const std::int64_t until = Now() + g_spinCounts;
        std::uint32_t posted = g_posted.load(std::memory_order_acquire);
        while (posted == seen) {
            if (Now() < until) {
                YieldProcessor();
            } else {
                WaitOnAddress(&g_posted, &seen, sizeof(seen), 100);
            }
            posted = g_posted.load(std::memory_order_acquire);
        }
        seen = posted;
        if (g_stop.load(std::memory_order_acquire)) {
            g_done.store(seen, std::memory_order_release);
            WakeByAddressAll(&g_done);
            if (g_doneEvent != nullptr) SetEvent(g_doneEvent);
            return 0;
        }
        g_stageJob.store(g_jobFn, std::memory_order_relaxed);
        if (g_jobFence != nullptr && g_uploadSync == 2 && *g_glewWaitSync != nullptr) {
            reinterpret_cast<GlWaitSync>(*g_glewWaitSync)(g_jobFence, 0, ~0ULL);
            reinterpret_cast<GlDeleteSync>(*g_glewDeleteSync)(g_jobFence);
        } else if (g_jobFence != nullptr && *g_glewClientWaitSync != nullptr) {
            // Wait on the CPU for the main thread's uploads, in 1 ms slices and
            // at most 100 ms: a fence that never signals must not stall the GPU
            // (a server-side glWaitSync would, and every later query read with it).
            g_stage.store(1, std::memory_order_relaxed);
            const auto wait = reinterpret_cast<GlClientWaitSync>(*g_glewClientWaitSync);
            LARGE_INTEGER fenceStart{};
            QueryPerformanceCounter(&fenceStart);
            bool signaled = false;
            for (int slice = 0; slice < 100 && !signaled; ++slice) {
                const unsigned int status = wait(g_jobFence, 0, 1'000'000ULL);
                signaled = status == kGlAlreadySignaled || status == kGlConditionSatisfied;
            }
            if (!signaled && g_fenceTimeouts++ < 3) {
                log::Write(log::Level::warning,
                           L"Render thread: the upload fence did not signal within 100 ms.");
            }
            LARGE_INTEGER fenceEnd{};
            QueryPerformanceCounter(&fenceEnd);
            g_fenceWaitQpc.fetch_add(fenceEnd.QuadPart - fenceStart.QuadPart,
                                     std::memory_order_relaxed);
            reinterpret_cast<GlDeleteSync>(*g_glewDeleteSync)(g_jobFence);
        }
        g_stage.store(2, std::memory_order_relaxed);
        g_jobFn(g_jobArg);
        g_stage.store(0, std::memory_order_relaxed);
        g_done.store(seen, std::memory_order_release);
        WakeByAddressAll(&g_done);
        if (g_doneEvent != nullptr) SetEvent(g_doneEvent);
    }
}

std::uint32_t g_asyncJobs = 0;

void WaitPrevious() noexcept {
    const std::uint32_t posted = g_posted.load(std::memory_order_relaxed);
    if (g_done.load(std::memory_order_acquire) != posted) {
        WaitFor(g_done, posted);
    }
}

// Posts a job (after the previous one has finished); waits for it unless async.
void Post(void (*fn)(void*), void* arg, void* fence, const bool wait = true) noexcept {
    WaitPrevious();
    g_jobFn = fn;
    g_jobArg = arg;
    g_jobFence = fence;
    const std::uint32_t sequence = g_posted.load(std::memory_order_relaxed) + 1;
    g_posted.store(sequence, std::memory_order_release);
    WakeByAddressSingle(&g_posted);
    if (wait) {
        WaitFor(g_done, sequence);
    }
}

struct ContextJob {
    void* context = nullptr;
    int result = 0;
};

bool g_finishOnMove = false;
unsigned int g_stressMoves = 0;
unsigned int g_ownedFrames = 0;

void MakeCurrentJob(void* arg) {
    auto* job = static_cast<ContextJob*>(arg);
    // Leaving this thread: everything the context was given here is done on
    // the GPU first (queries included).
    if (job->context == nullptr && g_finishOnMove) g_glFinish();
    job->result = g_makeCurrent(g_window, job->context);
}

void LogStall() noexcept {
    const std::uint32_t stage = g_stage.load(std::memory_order_relaxed);
    const auto job = reinterpret_cast<std::uintptr_t>(g_stageJob.load(std::memory_order_relaxed));
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(job), &module);
    wchar_t text[256]{};
    std::swprintf(text, std::size(text),
                  L"Render thread: the main thread has waited over 3 s; render thread stage %u "
                  L"(%s), job at module offset 0x%IX, moves out %u, back %u, handovers %u",
                  stage,
                  stage == 1 ? L"waiting for the upload fence" : stage == 2 ? L"running a job"
                                                                            : L"idle",
                  job - reinterpret_cast<std::uintptr_t>(module), g_movesOut, g_movesBack,
                  g_handovers);
    log::Write(log::Level::error, text);

    // The render thread's stack: return-address candidates as module+offset
    // (symbolize offline with the PDBs; stack scanning also finds stale values).
    if (g_thread == nullptr || SuspendThread(g_thread) == static_cast<DWORD>(-1)) return;
    CONTEXT context{};
    context.ContextFlags = CONTEXT_CONTROL;
    std::wstring frames;
    if (GetThreadContext(g_thread, &context)) {
        const auto describe = [](const std::uintptr_t address) -> std::wstring {
            MEMORY_BASIC_INFORMATION memory{};
            if (VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) !=
                    sizeof(memory) ||
                memory.State != MEM_COMMIT ||
                (memory.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                   PAGE_EXECUTE_WRITECOPY)) == 0) {
                return {};
            }
            HMODULE owner = nullptr;
            wchar_t name[MAX_PATH]{};
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(address), &owner) ||
                GetModuleFileNameW(owner, name, MAX_PATH) == 0) {
                return {};
            }
            const wchar_t* leaf = wcsrchr(name, L'\\');
            wchar_t entry[MAX_PATH + 32]{};
            std::swprintf(entry, std::size(entry), L" %s+0x%IX", leaf != nullptr ? leaf + 1 : name,
                          address - reinterpret_cast<std::uintptr_t>(owner));
            return entry;
        };
        frames = L"eip" + describe(context.Eip) + L"; stack:";
        unsigned int found = 0;
        for (std::uintptr_t at = context.Esp; found < 40 && at < context.Esp + 0x8000; at += 4) {
            MEMORY_BASIC_INFORMATION memory{};
            if (VirtualQuery(reinterpret_cast<const void*>(at), &memory, sizeof(memory)) !=
                    sizeof(memory) ||
                memory.State != MEM_COMMIT) {
                break;
            }
            const std::uintptr_t value = *reinterpret_cast<const std::uintptr_t*>(at);
            const std::wstring entry = describe(value);
            if (!entry.empty()) {
                frames += entry;
                ++found;
            }
        }
    }
    ResumeThread(g_thread);
    log::Write(log::Level::error, L"Render thread stack: " + frames);
    if (g_onStall != nullptr) g_onStall();
}

void Disable(const std::wstring& why) {
    g_failed = true;
    log::Write(log::Level::error, L"Render thread disabled: " + why);
}

void (*g_beforeMoveBack)() noexcept = nullptr;

void MoveBack(const std::size_t slot) noexcept {
    if (!g_renderOwns.load(std::memory_order_relaxed)) return;
    if (g_beforeMoveBack != nullptr) g_beforeMoveBack();
    g_glFinish(); // the upload context's work is complete before the game context returns
    ContextJob release{nullptr};
    Post(&MakeCurrentJob, &release, nullptr);
    if (g_makeCurrent(g_window, g_gameContext) != 0) {
        Disable(L"the game's context could not be made current on the main thread again");
    }
    g_renderOwns.store(false, std::memory_order_release);
    g_cleanFrames = 0;
    g_framesSinceMove = 0;
    ++g_movesBack;
    g_moveGeneration.fetch_add(1, std::memory_order_relaxed);
    if (slot < kSlots) {
        if (g_fallbacks[slot]++ < 3) {
            const char* name = census::LowLevelSlotName(slot);
            // Who asked: return-address candidates in the game on this stack.
            std::wstring callers;
            const auto exe = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
            MEMORY_BASIC_INFORMATION image{};
            VirtualQuery(reinterpret_cast<const void*>(exe + 0x1000), &image, sizeof(image));
            const std::uintptr_t textEnd = exe + 0x1000 + image.RegionSize;
            std::uintptr_t at = reinterpret_cast<std::uintptr_t>(&callers);
            for (unsigned int found = 0; found < 16 && at < reinterpret_cast<std::uintptr_t>(&callers) + 0x3000; at += 4) {
                const std::uintptr_t value = *reinterpret_cast<const std::uintptr_t*>(at);
                if (value > exe + 0x1000 && value < textEnd) {
                    wchar_t item[16];
                    swprintf_s(item, L" 0x%IX", value - exe);
                    callers += item;
                    ++found;
                }
            }
            log::Write(log::Level::info,
                       L"Render thread: context back on the main thread for GL-layer slot " +
                           std::to_wstring(slot) + L" (" +
                           std::wstring(name, name + std::strlen(name)) + L"); game stack:" +
                           callers);
        }
    }
}

std::uint32_t g_episodeLogs[kSlots] = {};

// Instead of moving the context back: the main thread's GL calls run on the
// render thread from here until the next scene frame (gl_marshal.h).
void StartMarshalEpisode(const std::size_t slot) noexcept {
    if (gl_marshal::Active()) return;
    if (g_beforeMoveBack != nullptr) g_beforeMoveBack(); // the frame in flight is done
    WaitPrevious();
    gl_marshal::Enter();
    if (slot < kSlots && g_episodeLogs[slot]++ < 3) {
        const char* name = census::LowLevelSlotName(slot);
        log::Write(log::Level::info,
                   L"Render thread: main-thread GL calls run on the render thread from "
                   L"GL-layer slot " + std::to_wstring(slot) + L" (" +
                       std::wstring(name, name + std::strlen(name)) + L")");
    }
}

std::uintptr_t __cdecl Guard(const std::uint32_t slot, std::uintptr_t) {
    if (GetCurrentThreadId() == g_mainThread && !g_allowed[slot]) {
        if (g_renderOwns.load(std::memory_order_relaxed)) {
            if (!g_mainInHandover) {
                if (gl_marshal::Installed()) {
                    StartMarshalEpisode(slot);
                } else {
                    MoveBack(slot);
                }
            }
        } else if (!g_mainInHandover) {
            g_dirty = true;
        }
    }
    return g_targets[slot];
}

bool InstallGuards(const HMODULE executable, std::wstring& error) {
    void* const* vtable = rtti::FindVtable(executable, "cLowLevelGraphicsSDL@hpl", error);
    if (vtable == nullptr) {
        error = L"cLowLevelGraphicsSDL: " + error;
        return false;
    }
    g_code = static_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (g_code == nullptr) {
        error = L"cannot allocate guard thunks";
        return false;
    }
    const auto guard = reinterpret_cast<std::uint32_t>(&Guard);
    const std::uint8_t stub[] = {
        0x9C, 0x60, 0xFF, 0x74, 0x24, 0x28, 0xFF, 0x74, 0x24, 0x28, 0xB8, 0, 0, 0, 0,
        0xFF, 0xD0, 0x83, 0xC4, 0x08, 0x89, 0x44, 0x24, 0x24, 0x61, 0x9D, 0xC3,
    };
    std::memcpy(g_code, stub, sizeof(stub));
    std::memcpy(g_code + 11, &guard, 4);
    const auto common = reinterpret_cast<std::uintptr_t>(g_code);
    std::uint8_t* next = g_code + 32;
    for (const std::uint8_t slot : kAllowed) g_allowed[slot] = true;

    auto** entries = const_cast<void**>(vtable);
    DWORD old = 0;
    if (!VirtualProtect(entries, kSlots * sizeof(void*), PAGE_READWRITE, &old)) {
        error = L"cannot unprotect the GL layer's vftable";
        return false;
    }
    for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
        g_targets[slot] = reinterpret_cast<std::uintptr_t>(entries[slot]);
        next[0] = 0x68;
        std::memcpy(next + 1, &slot, 4);
        next[5] = 0xE9;
        const auto rel = static_cast<std::int32_t>(
            common - (reinterpret_cast<std::uintptr_t>(next) + kThunkSize));
        std::memcpy(next + 6, &rel, 4);
        InterlockedExchangePointer(&entries[slot], next);
        next += kThunkSize;
    }
    DWORD ignored = 0;
    VirtualProtect(entries, kSlots * sizeof(void*), old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), g_code, 4096);
    return true;
}

void MoveOut() noexcept {
    // Leaving the main thread: its work in the game's context is done first.
    if (g_finishOnMove) g_glFinish();
    if (g_uploadContext == nullptr) {
        g_gameContext = g_getCurrentContext();
        g_window = g_getCurrentWindow();
        if (g_gameContext == nullptr || g_window == nullptr) {
            Disable(L"no current GL context at the first frame");
            return;
        }
        g_uploadWindow = g_window;
        if (g_hiddenUploadWindow && g_createWindow != nullptr) {
            // SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN: same GL attributes, so the
            // pixel formats match and the contexts can share.
            if (void* hidden = g_createWindow("AmnesiaTDD.FPSFix upload", 0, 0, 1, 1, 0x2 | 0x8)) {
                g_uploadWindow = hidden;
            } else {
                log::Write(log::Level::warning,
                           L"Render thread: no hidden window for the upload context; using the "
                           L"game window.");
            }
        }
        g_setAttribute(kSdlGlShareWithCurrentContext, 1);
        g_uploadContext = g_createContext(g_uploadWindow); // also made current here
        g_setAttribute(kSdlGlShareWithCurrentContext, 0);
        if (g_uploadContext == nullptr) {
            const char* sdl = g_getError();
            Disable(L"SDL_GL_CreateContext for the upload context failed: " +
                    std::wstring(sdl, sdl + std::strlen(sdl)));
            g_makeCurrent(g_window, g_gameContext);
            return;
        }
        if (g_doneEvent == nullptr) g_doneEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_thread = CreateThread(nullptr, 0, &Loop, nullptr, 0, nullptr);
        if (g_thread == nullptr) {
            Disable(L"cannot start the render thread");
            g_makeCurrent(g_window, g_gameContext);
            return;
        }
        crash_report::SetThread(1, g_thread);
        SetThreadPriority(g_thread, GetThreadPriority(GetCurrentThread()));
        SetThreadDescription(g_thread, L"AmnesiaTDD.FPSFix render");
        log::Write(log::Level::info,
                   L"Render thread: started; the main thread uses a shared upload context.");
    } else if (g_makeCurrent(g_uploadWindow, g_uploadContext) != 0) {
        Disable(L"the upload context could not be made current");
        g_makeCurrent(g_window, g_gameContext);
        return;
    }
    ContextJob bind{g_gameContext};
    Post(&MakeCurrentJob, &bind, nullptr);
    if (bind.result != 0) {
        Disable(L"the render thread could not take the game's context");
        g_makeCurrent(g_window, g_gameContext);
        return;
    }
    g_renderOwns.store(true, std::memory_order_release);
    g_framesSinceMove = 0;
    ++g_movesOut;
    g_moveGeneration.fetch_add(1, std::memory_order_relaxed);
    if (g_movesOut <= 3) {
        log::Write(log::Level::info, L"Render thread: the game's context is on the render thread.");
    }
}

} // namespace

bool Configure(const HMODULE executable, const unsigned int stableFrames,
               std::wstring& error, const bool finishOnMove, const unsigned int stressMoves,
               const unsigned int pumpWhileWaiting, const bool hiddenUploadWindow,
               const bool freshQueries) {
    g_hiddenUploadWindow = hiddenUploadWindow;
    g_pumpWhileWaiting = pumpWhileWaiting;
    g_finishOnMove = finishOnMove;
    g_stressMoves = stressMoves;
    const HMODULE sdl = GetModuleHandleW(L"SDL2.dll");
    const HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    const HMODULE glew = GetModuleHandleW(L"glew32.dll");
    if (sdl == nullptr || gl == nullptr || glew == nullptr) {
        error = L"Render thread: SDL2, opengl32 or glew32 is not loaded";
        return false;
    }
    g_makeCurrent = reinterpret_cast<SdlGlMakeCurrent>(GetProcAddress(sdl, "SDL_GL_MakeCurrent"));
    g_createContext =
        reinterpret_cast<SdlGlCreateContext>(GetProcAddress(sdl, "SDL_GL_CreateContext"));
    g_deleteContext =
        reinterpret_cast<SdlGlDeleteContext>(GetProcAddress(sdl, "SDL_GL_DeleteContext"));
    g_createWindow = reinterpret_cast<SdlCreateWindow>(GetProcAddress(sdl, "SDL_CreateWindow"));
    g_destroyWindow = reinterpret_cast<SdlDestroyWindow>(GetProcAddress(sdl, "SDL_DestroyWindow"));
    g_setAttribute = reinterpret_cast<SdlGlSetAttribute>(GetProcAddress(sdl, "SDL_GL_SetAttribute"));
    g_getCurrentContext =
        reinterpret_cast<SdlGlGetCurrentContext>(GetProcAddress(sdl, "SDL_GL_GetCurrentContext"));
    g_getCurrentWindow =
        reinterpret_cast<SdlGlGetCurrentWindow>(GetProcAddress(sdl, "SDL_GL_GetCurrentWindow"));
    g_getError = reinterpret_cast<SdlGetError>(GetProcAddress(sdl, "SDL_GetError"));
    g_glFinish = reinterpret_cast<GlVoid>(GetProcAddress(gl, "glFinish"));
    g_glFlush = reinterpret_cast<GlVoid>(GetProcAddress(gl, "glFlush"));
    g_glewFenceSync = reinterpret_cast<void**>(GetProcAddress(glew, "__glewFenceSync"));
    g_glewWaitSync = reinterpret_cast<void**>(GetProcAddress(glew, "__glewWaitSync"));
    g_glewDeleteSync = reinterpret_cast<void**>(GetProcAddress(glew, "__glewDeleteSync"));
    g_glewClientWaitSync =
        reinterpret_cast<void**>(GetProcAddress(glew, "__glewClientWaitSync"));
    if (g_makeCurrent == nullptr || g_createContext == nullptr || g_deleteContext == nullptr ||
        g_setAttribute == nullptr || g_getCurrentContext == nullptr ||
        g_getCurrentWindow == nullptr || g_getError == nullptr || g_glFinish == nullptr ||
        g_glFlush == nullptr || g_glewFenceSync == nullptr || g_glewWaitSync == nullptr ||
        g_glewDeleteSync == nullptr || g_glewClientWaitSync == nullptr) {
        error = L"Render thread: an SDL, GL or GLEW entry point is missing";
        return false;
    }
    if (!InstallGuards(executable, error)) {
        error = L"Render thread: " + error;
        return false;
    }
    gl_marshal::SetRunner([](void (*fn)(void*), void* arg) { Run(fn, arg, false); });
    if (freshQueries) {
        g_glewGenQueries = reinterpret_cast<void**>(GetProcAddress(glew, "__glewGenQueriesARB"));
        g_glewDeleteQueries =
            reinterpret_cast<void**>(GetProcAddress(glew, "__glewDeleteQueriesARB"));
        std::wstring queryError;
        if (g_glewGenQueries == nullptr || g_glewDeleteQueries == nullptr ||
            !InstallQueryRename(executable, queryError)) {
            log::Write(log::Level::warning,
                       L"Render thread: occlusion queries keep their names across moves (" +
                           queryError + L")");
        }
    }
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    g_spinCounts = frequency.QuadPart / 20000; // 50 microseconds
    g_stableFrames = stableFrames;
    g_enabled = true;
    return true;
}

bool Enabled() noexcept {
    return g_enabled && !g_failed;
}

void SetMainThread() noexcept {
    g_mainThread = GetCurrentThreadId();
}

void BeforeFrame() noexcept {
    if (!Enabled()) return;
    gl_marshal::Leave(); // a scene frame ends a main-thread GL episode
    ++g_framesSinceMove;
    if (g_renderOwns.load(std::memory_order_relaxed)) {
        if (g_stressMoves != 0 && ++g_ownedFrames >= g_stressMoves) {
            g_ownedFrames = 0;
            MoveBack(kSlots); // diagnostic: StressMoves
        }
        return;
    }
    if (g_dirty) {
        g_cleanFrames = 0;
        g_dirty = false;
        return;
    }
    if (++g_cleanFrames >= g_stableFrames) {
        MoveOut();
    }
}

bool OwnsContext() noexcept {
    return g_renderOwns.load(std::memory_order_relaxed);
}

void Run(void (*fn)(void*), void* arg, const bool fenceUploads) noexcept {
    if (!OwnsContext() || GetCurrentThreadId() != g_mainThread) {
        g_mainInHandover = true;
        fn(arg);
        g_mainInHandover = false;
        return;
    }
    void* fence = fenceUploads ? MakeUploadFence() : nullptr;
    g_mainInHandover = true;
    Post(fn, arg, fence);
    g_mainInHandover = false;
    ++g_handovers;
}

bool Submit(void (*fn)(void*), void* arg, const bool fenceUploads) noexcept {
    if (!OwnsContext() || GetCurrentThreadId() != g_mainThread) {
        g_mainInHandover = true;
        fn(arg);
        g_mainInHandover = false;
        return false;
    }
    WaitPrevious();
    void* fence = fenceUploads ? MakeUploadFence() : nullptr;
    Post(fn, arg, fence, false);
    ++g_asyncJobs;
    return true;
}

void SetOnStall(void (*fn)() noexcept) noexcept {
    g_onStall = fn;
}

void SetBeforeMoveBack(void (*fn)() noexcept) noexcept {
    g_beforeMoveBack = fn;
}

DWORD ThreadId() noexcept {
    return g_thread != nullptr ? GetThreadId(g_thread) : 0;
}

void SetUploadSync(const unsigned int mode) noexcept {
    g_uploadSync = mode;
}

std::int64_t TakeFenceWaitQpc() noexcept {
    return g_fenceWaitQpc.exchange(0, std::memory_order_relaxed);
}

unsigned int FramesSinceMove() noexcept {
    return g_framesSinceMove;
}

bool Busy() noexcept {
    return g_done.load(std::memory_order_acquire) != g_posted.load(std::memory_order_acquire);
}

void WaitIdle() noexcept {
    if (g_thread != nullptr) {
        WaitPrevious();
    }
}

void Shutdown() noexcept {
    if (!g_enabled) return;
    WaitIdle();
    if (g_renderOwns.load(std::memory_order_relaxed)) {
        MoveBack(kSlots);
    }
    if (g_thread != nullptr) {
        g_stop.store(true, std::memory_order_release);
        const std::uint32_t sequence = g_posted.load(std::memory_order_relaxed) + 1;
        g_posted.store(sequence, std::memory_order_release);
        WakeByAddressSingle(&g_posted);
        WaitForSingleObject(g_thread, 2000);
        CloseHandle(g_thread);
        g_thread = nullptr;
    }
    if (g_uploadContext != nullptr) {
        g_deleteContext(g_uploadContext);
        g_uploadContext = nullptr;
    }
    if (g_uploadWindow != nullptr && g_uploadWindow != g_window && g_destroyWindow != nullptr) {
        g_destroyWindow(g_uploadWindow);
    }
    g_uploadWindow = nullptr;
    std::wstring slots;
    for (std::size_t slot = 0; slot < kSlots; ++slot) {
        if (g_fallbacks[slot] == 0) continue;
        const char* name = census::LowLevelSlotName(slot);
        slots += L" " + std::wstring(name, name + std::strlen(name)) + L"=" +
                 std::to_wstring(g_fallbacks[slot]);
    }
    log::Write(log::Level::info,
               L"Render thread: " + std::to_wstring(g_handovers) + L" handovers, " +
                   std::to_wstring(g_asyncJobs) + L" asynchronous presents, " +
                   std::to_wstring(g_movesOut) + L" moves to the render thread, " +
                   std::to_wstring(g_fencesCreated) + L" upload fences (" +
                   std::to_wstring(g_fencesSkipped) + L" jobs without, sync mode " +
                   std::to_wstring(g_uploadSync) + L"), " +
                   std::to_wstring(g_fenceTimeouts) + L" upload fence timeouts, " +
                   std::to_wstring(g_sentMessageWakes) + L" waits woken by messages, " +
                   std::to_wstring(g_postedMessagesPumped) + L" messages pumped while waiting, " +
                   std::to_wstring(g_movesBack) + L" back, " +
                   std::to_wstring(g_queriesRenamed) + L" occlusion queries renamed after moves, " +
                   std::to_wstring(gl_marshal::MarshaledCalls()) + L" main-thread GL calls run here in " +
                   std::to_wstring(gl_marshal::Episodes()) + L" episodes" +
                   (slots.empty() ? std::wstring(L".") : L"; fallbacks by slot:" + slots));
    if (gl_marshal::Installed()) {
        log::Write(log::Level::info,
                   L"GL marshal: main-thread calls during episodes by function:" +
                       gl_marshal::Summary());
    }
}

} // namespace atdd::render_thread
