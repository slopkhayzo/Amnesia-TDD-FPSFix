#include "render_thread.h"

#include "census.h"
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
using SdlGlDeleteContext = void(__cdecl*)(void* context);
using SdlGlSetAttribute = int(__cdecl*)(int attribute, int value);
using SdlGlGetCurrentContext = void*(__cdecl*)();
using SdlGlGetCurrentWindow = void*(__cdecl*)();
using SdlGetError = const char*(__cdecl*)();
using GlVoid = void(__stdcall*)();
using GlFenceSync = void*(__stdcall*)(unsigned int condition, unsigned int flags);
using GlWaitSync = void(__stdcall*)(void* sync, unsigned int flags, unsigned long long timeout);
using GlDeleteSync = void(__stdcall*)(void* sync);

constexpr int kSdlGlShareWithCurrentContext = 22;
constexpr unsigned int kGlSyncGpuCommandsComplete = 0x9117;
constexpr unsigned long long kGlTimeoutIgnored = 0xFFFFFFFFFFFFFFFFULL;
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

bool g_enabled = false;
bool g_failed = false;
unsigned int g_stableFrames = 120;
DWORD g_mainThread = 0;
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

void LogStall() noexcept;

std::int64_t Now() noexcept {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

void WaitFor(std::atomic<std::uint32_t>& value, const std::uint32_t target) noexcept {
    const std::int64_t start = Now();
    const std::int64_t until = start + g_spinCounts;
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
        if (seen != target) {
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
            return 0;
        }
        g_stageJob.store(g_jobFn, std::memory_order_relaxed);
        if (g_jobFence != nullptr && g_glewWaitSync != nullptr && *g_glewWaitSync != nullptr) {
            g_stage.store(1, std::memory_order_relaxed);
            reinterpret_cast<GlWaitSync>(*g_glewWaitSync)(g_jobFence, 0, kGlTimeoutIgnored);
            reinterpret_cast<GlDeleteSync>(*g_glewDeleteSync)(g_jobFence);
        }
        g_stage.store(2, std::memory_order_relaxed);
        g_jobFn(g_jobArg);
        g_stage.store(0, std::memory_order_relaxed);
        g_done.store(seen, std::memory_order_release);
        WakeByAddressAll(&g_done);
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

void MakeCurrentJob(void* arg) {
    auto* job = static_cast<ContextJob*>(arg);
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
}

void Disable(const std::wstring& why) {
    g_failed = true;
    log::Write(log::Level::error, L"Render thread disabled: " + why);
}

void MoveBack(const std::size_t slot) noexcept {
    if (!g_renderOwns.load(std::memory_order_relaxed)) return;
    g_glFinish(); // the upload context's work is complete before the game context returns
    ContextJob release{nullptr};
    Post(&MakeCurrentJob, &release, nullptr);
    if (g_makeCurrent(g_window, g_gameContext) != 0) {
        Disable(L"the game's context could not be made current on the main thread again");
    }
    g_renderOwns.store(false, std::memory_order_release);
    g_cleanFrames = 0;
    ++g_movesBack;
    if (slot < kSlots) {
        if (g_fallbacks[slot]++ < 3) {
            const char* name = census::LowLevelSlotName(slot);
            log::Write(log::Level::info,
                       L"Render thread: context back on the main thread for GL-layer slot " +
                           std::to_wstring(slot) + L" (" +
                           std::wstring(name, name + std::strlen(name)) + L")");
        }
    }
}

std::uintptr_t __cdecl Guard(const std::uint32_t slot, std::uintptr_t) {
    if (GetCurrentThreadId() == g_mainThread && !g_allowed[slot]) {
        if (g_renderOwns.load(std::memory_order_relaxed)) {
            if (!g_mainInHandover) MoveBack(slot);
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
    if (g_uploadContext == nullptr) {
        g_gameContext = g_getCurrentContext();
        g_window = g_getCurrentWindow();
        if (g_gameContext == nullptr || g_window == nullptr) {
            Disable(L"no current GL context at the first frame");
            return;
        }
        g_setAttribute(kSdlGlShareWithCurrentContext, 1);
        g_uploadContext = g_createContext(g_window); // also made current here
        g_setAttribute(kSdlGlShareWithCurrentContext, 0);
        if (g_uploadContext == nullptr) {
            const char* sdl = g_getError();
            Disable(L"SDL_GL_CreateContext for the upload context failed: " +
                    std::wstring(sdl, sdl + std::strlen(sdl)));
            g_makeCurrent(g_window, g_gameContext);
            return;
        }
        g_thread = CreateThread(nullptr, 0, &Loop, nullptr, 0, nullptr);
        if (g_thread == nullptr) {
            Disable(L"cannot start the render thread");
            g_makeCurrent(g_window, g_gameContext);
            return;
        }
        SetThreadPriority(g_thread, GetThreadPriority(GetCurrentThread()));
        SetThreadDescription(g_thread, L"AmnesiaTDD.FPSFix render");
        log::Write(log::Level::info,
                   L"Render thread: started; the main thread uses a shared upload context.");
    } else if (g_makeCurrent(g_window, g_uploadContext) != 0) {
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
    ++g_movesOut;
    if (g_movesOut <= 3) {
        log::Write(log::Level::info, L"Render thread: the game's context is on the render thread.");
    }
}

} // namespace

bool Configure(const HMODULE executable, const unsigned int stableFrames,
               std::wstring& error) {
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
    if (g_makeCurrent == nullptr || g_createContext == nullptr || g_deleteContext == nullptr ||
        g_setAttribute == nullptr || g_getCurrentContext == nullptr ||
        g_getCurrentWindow == nullptr || g_getError == nullptr || g_glFinish == nullptr ||
        g_glFlush == nullptr || g_glewFenceSync == nullptr || g_glewWaitSync == nullptr ||
        g_glewDeleteSync == nullptr) {
        error = L"Render thread: an SDL, GL or GLEW entry point is missing";
        return false;
    }
    if (!InstallGuards(executable, error)) {
        error = L"Render thread: " + error;
        return false;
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
    if (!Enabled() || g_renderOwns.load(std::memory_order_relaxed)) return;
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
    void* fence = nullptr;
    if (fenceUploads && *g_glewFenceSync != nullptr) {
        fence = reinterpret_cast<GlFenceSync>(*g_glewFenceSync)(kGlSyncGpuCommandsComplete, 0);
        g_glFlush();
    }
    g_mainInHandover = true;
    Post(fn, arg, fence);
    g_mainInHandover = false;
    ++g_handovers;
}

bool Submit(void (*fn)(void*), void* arg) noexcept {
    if (!OwnsContext() || GetCurrentThreadId() != g_mainThread) {
        g_mainInHandover = true;
        fn(arg);
        g_mainInHandover = false;
        return false;
    }
    Post(fn, arg, nullptr, false);
    ++g_asyncJobs;
    return true;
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
                   std::to_wstring(g_movesBack) + L" back" +
                   (slots.empty() ? std::wstring(L".") : L"; fallbacks by slot:" + slots));
}

} // namespace atdd::render_thread
