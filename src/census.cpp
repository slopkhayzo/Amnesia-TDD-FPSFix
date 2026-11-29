#include "census.h"

#include "iat_hook.h"
#include "logger.h"
#include "rtti.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace atdd::census {
namespace {

constexpr std::size_t kMaxSlots = 4096;
constexpr std::size_t kPhases = static_cast<std::size_t>(Phase::count);
constexpr std::size_t kCallers = 4;
constexpr std::size_t kThunkSize = 10; // push imm32; jmp rel32

// The names of iLowLevelGraphics' virtual methods in declaration order. MSVC
// may order the methods of an overload group differently; those carry '~'.
const char* const kLowLevelNames[] = {
    "~iLowLevelGraphics", "Init", "GetGpuProgramFormat", "GetCaps", "ShowCursor",
    "SetWindowGrab", "SetRelativeMouse", "SetWindowCaption", "GetWindowMouseFocus",
    "GetWindowInputFocus", "GetWindowIsVisible", "GetMultisampling", "GetScreenSizeFloat",
    "GetScreenSizeInt", "GetFullscreenModeActive", "SetVsyncActive",
    "SetMultisamplingActive", "SetGammaCorrection", "GetGammaCorrection", "CreateFontData",
    "CreateGpuProgram", "CreateGpuShader", "CreateTexture", "CreateVertexBuffer",
    "CreateFrameBuffer", "CreateDepthStencilBuffer", "CreateOcclusionQuery",
    "ClearFrameBuffer", "SetClearColor", "SetClearDepth", "SetClearStencil",
    "FlushRendering", "WaitAndFinishRendering", "SwapBuffers", "CopyFrameBufferToTexure",
    "CopyFrameBufferToBitmap", "SetCurrentFrameBuffer", "GetCurrentFrameBuffer",
    "SetFrameBufferDrawTargets", "SetColorWriteActive", "SetDepthWriteActive",
    "SetCullActive", "SetCullMode", "SetDepthTestActive", "SetDepthTestFunc",
    "SetAlphaTestActive", "SetAlphaTestFunc", "SetStencilActive", "SetStencilWriteMask",
    "SetStencil", "SetStencilTwoSide", "SetScissorActive", "SetScissorRect", "SetClipPlane",
    "GetClipPlane", "SetClipPlaneActive", "SetColor", "SetBlendActive", "SetBlendFunc",
    "SetBlendFuncSeparate", "SetPolygonOffsetActive", "SetPolygonOffset", "PushMatrix",
    "PopMatrix", "SetIdentityMatrix", "SetMatrix", "~SetOrthoProjection",
    "~SetOrthoProjection", "SetTexture", "SetActiveTextureUnit", "SetTextureEnv",
    "SetTextureConstantColor", "DrawTriangle", "~DrawQuad", "~DrawQuad", "~DrawQuad",
    "~DrawQuad", "~DrawQuad", "~DrawQuad", "~DrawQuad", "DrawQuadMultiTex", "~DrawLine",
    "~DrawLine", "DrawBoxMinMax", "~DrawSphere", "~DrawSphere", "~DrawLineQuad",
    "~DrawLineQuad", "~AddVertexToBatch", "~AddVertexToBatch", "~AddVertexToBatch",
    "AddVertexToBatch_Size2D", "AddVertexToBatch_Raw", "AddIndexToBatch",
    "AddTexCoordToBatch", "SetBatchTextureUnitActive", "FlushTriBatch", "FlushQuadBatch",
    "ClearBatch",
};

struct Slot {
    std::string name;
    std::uintptr_t target = 0;
};

std::vector<Slot> g_slots;                       // written before thunks go live
std::array<std::uintptr_t, kMaxSlots> g_targets{}; // read by every thunk call
std::array<std::array<std::atomic<std::uint32_t>, kPhases * 2>, kMaxSlots> g_counts{};
std::array<std::array<std::atomic<std::uint32_t>, kCallers>, kMaxSlots> g_callers{};
std::atomic<std::uint32_t> g_phase{0};
std::atomic<DWORD> g_mainThread{0};
std::uintptr_t g_imageBase = 0;
std::uint8_t* g_code = nullptr;
std::size_t g_codeUsed = 0;
std::size_t g_codeSize = 0;
std::uintptr_t g_common = 0;
bool g_enabled = false;
bool g_glewDone = false;
std::wstring g_outputPath;
HANDLE g_stallFile = INVALID_HANDLE_VALUE;
char g_stallLine[256];

// The last calls per thread kind (main, other), for stall diagnostics.
struct Recent {
    std::uint32_t slot;
    std::uint32_t phase;
    std::int64_t qpc;
};
constexpr std::size_t kRecent = 256;
std::array<std::array<Recent, kRecent>, 2> g_recent{};
std::array<std::atomic<std::uint32_t>, 2> g_recentNext{};

// Called by the common stub: counts and returns the original target.
std::uintptr_t __cdecl Count(const std::uint32_t slot, const std::uintptr_t returnAddress) {
    const DWORD mainThread = g_mainThread.load(std::memory_order_relaxed);
    const bool main = mainThread == 0 || GetCurrentThreadId() == mainThread;
    const std::uint32_t phase = main ? g_phase.load(std::memory_order_relaxed) : 0U;
    g_counts[slot][phase * 2 + (main ? 0 : 1)].fetch_add(1, std::memory_order_relaxed);
    {
        const std::size_t kind = main ? 0 : 1;
        const std::uint32_t at =
            g_recentNext[kind].fetch_add(1, std::memory_order_relaxed) % kRecent;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        g_recent[kind][at] = {slot, phase, now.QuadPart};
    }
    const bool interesting = !main || (phase != static_cast<std::uint32_t>(Phase::render) &&
                                       phase != static_cast<std::uint32_t>(Phase::present));
    if (interesting) {
        const auto rva = static_cast<std::uint32_t>(returnAddress - g_imageBase);
        for (auto& caller : g_callers[slot]) {
            std::uint32_t seen = caller.load(std::memory_order_relaxed);
            if (seen == rva) break;
            if (seen == 0 && caller.compare_exchange_strong(seen, rva)) break;
            if (seen == rva) break;
        }
    }
    return g_targets[slot];
}

bool EmitCommon() {
    g_codeSize = 64 * 1024;
    g_code = static_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, g_codeSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (g_code == nullptr) return false;
    const auto count = reinterpret_cast<std::uint32_t>(&Count);
    const std::uint8_t stub[] = {
        0x9C,                         // pushfd
        0x60,                         // pushad
        0xFF, 0x74, 0x24, 0x28,       // push [esp+40]   return address
        0xFF, 0x74, 0x24, 0x28,       // push [esp+40]   slot
        0xB8, 0, 0, 0, 0,             // mov eax, Count
        0xFF, 0xD0,                   // call eax
        0x83, 0xC4, 0x08,             // add esp, 8
        0x89, 0x44, 0x24, 0x24,       // mov [esp+36], eax  (slot -> target)
        0x61,                         // popad
        0x9D,                         // popfd
        0xC3,                         // ret                (to the target)
    };
    std::memcpy(g_code, stub, sizeof(stub));
    std::memcpy(g_code + 11, &count, 4);
    g_common = reinterpret_cast<std::uintptr_t>(g_code);
    g_codeUsed = (sizeof(stub) + 15) & ~std::size_t{15};
    return true;
}

// A thunk for a new slot; the caller publishes it afterwards.
void* MakeThunk(const std::string& name, const std::uintptr_t target) {
    if (g_slots.size() >= kMaxSlots || g_codeUsed + kThunkSize > g_codeSize) return nullptr;
    const auto slot = static_cast<std::uint32_t>(g_slots.size());
    g_slots.push_back({name, target});
    g_targets[slot] = target;
    std::uint8_t* thunk = g_code + g_codeUsed;
    thunk[0] = 0x68;
    std::memcpy(thunk + 1, &slot, 4);
    thunk[5] = 0xE9;
    const auto rel = static_cast<std::int32_t>(
        g_common - (reinterpret_cast<std::uintptr_t>(thunk) + kThunkSize));
    std::memcpy(thunk + 6, &rel, 4);
    g_codeUsed += kThunkSize;
    FlushInstructionCache(GetCurrentProcess(), thunk, kThunkSize);
    return thunk;
}

bool PatchPointer(void** where, void* value) {
    DWORD old = 0;
    if (!VirtualProtect(where, sizeof(void*), PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(where, value);
    DWORD ignored = 0;
    VirtualProtect(where, sizeof(void*), old, &ignored);
    return true;
}

void RedirectOpenGlImports(const HMODULE executable) {
    const auto* base = reinterpret_cast<const std::uint8_t*>(executable);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    unsigned int redirected = 0;
    for (const auto* descriptor =
             reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
         descriptor->Name != 0; ++descriptor) {
        if (_stricmp(reinterpret_cast<const char*>(base + descriptor->Name), "opengl32.dll") != 0) {
            continue;
        }
        const auto* names =
            reinterpret_cast<const IMAGE_THUNK_DATA32*>(base + descriptor->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA32*>(
            const_cast<std::uint8_t*>(base) + descriptor->FirstThunk);
        for (std::size_t index = 0; names[index].u1.AddressOfData != 0; ++index) {
            if (IMAGE_SNAP_BY_ORDINAL32(names[index].u1.Ordinal)) continue;
            const auto* byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                base + names[index].u1.AddressOfData);
            void** slot = reinterpret_cast<void**>(&slots[index].u1.Function);
            void* thunk = MakeThunk(reinterpret_cast<const char*>(byName->Name),
                                    reinterpret_cast<std::uintptr_t>(*slot));
            if (thunk != nullptr && PatchPointer(slot, thunk)) ++redirected;
        }
    }
    log::Write(log::Level::info,
               L"Census: " + std::to_wstring(redirected) + L" OpenGL imports redirected.");
}

const char* PhaseName(const std::size_t phase) {
    static const char* const names[] = {"other", "tick", "ondraw", "render", "postrender",
                                        "present"};
    return phase < kPhases ? names[phase] : "?";
}

} // namespace

bool Enabled() noexcept {
    return g_enabled;
}

const char* LowLevelSlotName(const std::size_t slot) noexcept {
    return slot < std::size(kLowLevelNames) ? kLowLevelNames[slot] : "?";
}

bool Install(const HMODULE executable, const std::wstring& outputPath, std::wstring& error) {
    g_imageBase = reinterpret_cast<std::uintptr_t>(executable);
    g_outputPath = outputPath;
    g_stallFile = CreateFileW((outputPath + L".stall.txt").c_str(), GENERIC_WRITE,
                              FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (!EmitCommon()) {
        error = L"Census: cannot allocate thunk memory";
        return false;
    }
    void* const* vtable = rtti::FindVtable(executable, "cLowLevelGraphicsSDL@hpl", error);
    if (vtable == nullptr) {
        error = L"Census: cLowLevelGraphicsSDL: " + error;
        return false;
    }
    constexpr std::size_t kSlots = std::size(kLowLevelNames);
    std::array<void*, kSlots> thunks{};
    for (std::size_t index = 0; index < kSlots; ++index) {
        thunks[index] = MakeThunk(std::string("LLG.") + kLowLevelNames[index],
                                  reinterpret_cast<std::uintptr_t>(vtable[index]));
    }
    DWORD old = 0;
    auto** entries = const_cast<void**>(vtable);
    if (!VirtualProtect(entries, kSlots * sizeof(void*), PAGE_READWRITE, &old)) {
        error = L"Census: cannot unprotect the vftable";
        return false;
    }
    for (std::size_t index = 0; index < kSlots; ++index) {
        if (thunks[index] != nullptr) {
            InterlockedExchangePointer(&entries[index], thunks[index]);
        }
    }
    DWORD ignored = 0;
    VirtualProtect(entries, kSlots * sizeof(void*), old, &ignored);
    RedirectOpenGlImports(executable);
    g_enabled = true;
    log::Write(log::Level::info, L"Census: " + std::to_wstring(kSlots) +
                                     L" cLowLevelGraphicsSDL slots redirected.");
    return true;
}

void OnFirstFrame() noexcept {
    if (!g_enabled || g_glewDone) return;
    g_glewDone = true;
    const HMODULE glew = GetModuleHandleW(L"glew32.dll");
    if (glew == nullptr) return;
    const auto* base = reinterpret_cast<const std::uint8_t*>(glew);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(
        base + directory.VirtualAddress);
    const auto* names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
    const auto* ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
    const auto* functions = reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions);
    unsigned int redirected = 0;
    for (DWORD index = 0; index < exports->NumberOfNames; ++index) {
        const char* name = reinterpret_cast<const char*>(base + names[index]);
        if (std::strncmp(name, "__glew", 6) != 0) continue;
        auto** variable = reinterpret_cast<void**>(
            const_cast<std::uint8_t*>(base) + functions[ordinals[index]]);
        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(*variable, &memory, sizeof(memory)) != sizeof(memory) ||
            memory.State != MEM_COMMIT ||
            (memory.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                               PAGE_EXECUTE_WRITECOPY)) == 0) {
            continue; // not a loaded function pointer
        }
        void* thunk = MakeThunk(std::string("gl") + (name + 6),
                                reinterpret_cast<std::uintptr_t>(*variable));
        if (thunk != nullptr && PatchPointer(variable, thunk)) ++redirected;
    }
    log::Write(log::Level::info,
               L"Census: " + std::to_wstring(redirected) + L" GLEW pointers redirected.");
}

void SetMainThread() noexcept {
    g_mainThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
}

void SetPhase(const Phase phase) noexcept {
    g_phase.store(static_cast<std::uint32_t>(phase), std::memory_order_relaxed);
}

Phase CurrentPhase() noexcept {
    return static_cast<Phase>(g_phase.load(std::memory_order_relaxed));
}

// Written without touching the heap: the stall may come with a damaged one.

void StallWrite(const char* text) noexcept {
    if (g_stallFile == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(g_stallFile, text, static_cast<DWORD>(std::strlen(text)), &written, nullptr);
}

void DumpRecent() noexcept {
    if (!g_enabled) return;
    LARGE_INTEGER frequency{};
    LARGE_INTEGER now{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    for (std::size_t kind = 0; kind < 2; ++kind) {
        const std::uint32_t next = g_recentNext[kind].load(std::memory_order_relaxed);
        StallWrite(kind == 0 ? "== last main-thread calls (oldest first)\r\n"
                             : "== last other-thread calls (oldest first)\r\n");
        const std::uint32_t count = next < kRecent ? next : static_cast<std::uint32_t>(kRecent);
        for (std::uint32_t index = next - count; index != next; ++index) {
            const Recent& recent = g_recent[kind][index % kRecent];
            if (recent.slot >= g_slots.size()) continue;
            std::snprintf(g_stallLine, sizeof(g_stallLine), "%s %s -%.3f ms\r\n",
                          g_slots[recent.slot].name.c_str(), PhaseName(recent.phase),
                          static_cast<double>(now.QuadPart - recent.qpc) * 1000.0 /
                              static_cast<double>(frequency.QuadPart));
            StallWrite(g_stallLine);
        }
    }
    FlushFileBuffers(g_stallFile);
}

void Write() noexcept {
    if (!g_enabled) return;
    const HANDLE file = CreateFileW(g_outputPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                    nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    std::string out = "name,phase,thread,count,callers\n";
    char line[512];
    for (std::size_t slot = 0; slot < g_slots.size(); ++slot) {
        std::string callers;
        for (const auto& caller : g_callers[slot]) {
            const std::uint32_t rva = caller.load(std::memory_order_relaxed);
            if (rva == 0) continue;
            char text[16];
            std::snprintf(text, sizeof(text), "%s0x%X", callers.empty() ? "" : " ", rva);
            callers += text;
        }
        for (std::size_t phase = 0; phase < kPhases; ++phase) {
            for (std::size_t thread = 0; thread < 2; ++thread) {
                const std::uint32_t count =
                    g_counts[slot][phase * 2 + thread].load(std::memory_order_relaxed);
                if (count == 0) continue;
                std::snprintf(line, sizeof(line), "%s,%s,%s,%u,%s\n", g_slots[slot].name.c_str(),
                              PhaseName(phase), thread == 0 ? "main" : "other", count,
                              callers.c_str());
                out += line;
            }
        }
    }
    DWORD written = 0;
    WriteFile(file, out.data(), static_cast<DWORD>(out.size()), &written, nullptr);
    CloseHandle(file);
    log::Write(log::Level::info, L"Census written: " + g_outputPath);
}

} // namespace atdd::census
