#include "gl_marshal.h"

#include "logger.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace atdd::gl_marshal {
namespace {

constexpr std::size_t kMaxEntries = 4096;
constexpr std::size_t kThunkSize = 10; // push imm32; jmp rel32
constexpr std::size_t kArgBytes = 128; // copied for every call (GL takes at most 60)

// Read by the generated code.
volatile std::uint8_t g_active = 0;
volatile char g_mainCalled = 0; // the main thread called GL (outside episodes) since taken
DWORD g_mainThread = 0;
std::uintptr_t g_targets[kMaxEntries];
// Diagnostics: name, calls from the main thread during episodes / outside
// them (counted only for "watched" entries, which always take the slow path),
// and entries that never marshal (run on the main thread even in episodes).
const char* g_names[kMaxEntries];
std::uint32_t g_inEpisode[kMaxEntries];
std::uint32_t g_outside[kMaxEntries];
bool g_direct[kMaxEntries];
std::uint32_t g_popped = 0; // bytes the last marshaled call took off the stack

std::uint8_t* g_code = nullptr;
std::size_t g_codeSize = 0;
std::size_t g_codeUsed = 0;
std::uintptr_t g_common = 0;
std::uintptr_t g_commonWatched = 0; // pop eax; jmp slow
std::size_t g_entries = 0;
bool g_installed = false;
bool g_glewDone = false;
void (*g_run)(void (*)(void*), void*) = nullptr;
std::uint32_t g_marshaled = 0;
std::uint32_t g_episodes = 0;

// Calls target(args...) for a stdcall function whose argument size is not
// known: copies kArgBytes of arguments, and measures what the callee popped.
__declspec(naked) std::uint32_t __cdecl InvokeStdcall(std::uintptr_t /*target*/,
                                                      const void* /*args*/,
                                                      std::uint32_t* /*popped*/) {
    __asm {
        push ebp
        mov ebp, esp
        push esi
        push edi
        push ebx
        sub esp, 128
        mov esi, [ebp + 12]
        mov edi, esp
        mov ecx, 32
        cld
        rep movsd
        mov ebx, esp
        call dword ptr [ebp + 8]
        mov ecx, esp
        sub ecx, ebx
        mov edx, [ebp + 16]
        mov [edx], ecx
        lea esp, [ebp - 12]
        pop ebx
        pop edi
        pop esi
        pop ebp
        ret
    }
}

struct Call {
    std::uintptr_t target;
    const void* args;
    std::uint32_t result;
    std::uint32_t popped;
};

void CallJob(void* arg) {
    auto* call = static_cast<Call*>(arg);
    call->result = InvokeStdcall(call->target, call->args, &call->popped);
}

// From the generated code (main thread, during an episode).
std::uint32_t __cdecl Marshal(const std::uint32_t entry, const void* args) {
    Call call{g_targets[entry], args, 0, 0};
    const bool episode = g_active != 0;
    ++(episode ? g_inEpisode : g_outside)[entry];
    if (!episode || g_direct[entry]) g_mainCalled = 1; // runs here, on the upload context
    if (episode && !g_direct[entry] && g_run != nullptr) {
        g_run(&CallJob, &call);
        ++g_marshaled;
    } else {
        CallJob(&call);
    }
    g_popped = call.popped;
    return call.result;
}

bool EmitCommon() {
    g_codeSize = kMaxEntries * kThunkSize + 256;
    g_code = static_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, g_codeSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (g_code == nullptr) return false;
    std::uint8_t* at = g_code;
    const auto put = [&](std::initializer_list<std::uint8_t> bytes) {
        for (const std::uint8_t byte : bytes) *at++ = byte;
    };
    const auto put32 = [&](const std::uint32_t value) {
        std::memcpy(at, &value, 4);
        at += 4;
    };
    // stack on entry: [entry][return][args...]; eax, ecx, edx are free at a
    // stdcall function's entry.
    put({0x58});                                                // pop eax (entry)
    put({0x80, 0x3D}); put32(reinterpret_cast<std::uint32_t>(&g_active)); put({0x00});
                                                                // cmp byte [g_active], 0
    std::uint8_t* jneSlow = at;
    put({0x75, 0x00});                                          // jne slow
    // fast path: a main-thread call goes to the upload context; note it
    put({0x64, 0x8B, 0x0D}); put32(0x24);                       // mov ecx, fs:[0x24]
    put({0x3B, 0x0D}); put32(reinterpret_cast<std::uint32_t>(&g_mainThread));
                                                                // cmp ecx, [g_mainThread]
    std::uint8_t* jneDirect = at;
    put({0x75, 0x00});                                          // jne direct
    put({0xC6, 0x05}); put32(reinterpret_cast<std::uint32_t>(&g_mainCalled)); put({0x01});
                                                                // mov byte [g_mainCalled], 1
    std::uint8_t* direct = at;
    jneDirect[1] = static_cast<std::uint8_t>(direct - (jneDirect + 2));
    put({0xFF, 0x24, 0x85}); put32(reinterpret_cast<std::uint32_t>(g_targets));
                                                                // jmp [g_targets + eax*4]
    std::uint8_t* slow = at;
    jneSlow[1] = static_cast<std::uint8_t>(slow - (jneSlow + 2));
    // slow: only the main thread marshals
    put({0x64, 0x8B, 0x0D}); put32(0x24);                       // mov ecx, fs:[0x24] (thread id)
    put({0x3B, 0x0D}); put32(reinterpret_cast<std::uint32_t>(&g_mainThread));
                                                                // cmp ecx, [g_mainThread]
    put({0x75});                                                // jne direct
    put({static_cast<std::uint8_t>(direct - (at + 1))});
    put({0x8D, 0x54, 0x24, 0x04});                              // lea edx, [esp+4] (args)
    put({0x52});                                                // push edx
    put({0x50});                                                // push eax
    put({0xB8}); put32(reinterpret_cast<std::uint32_t>(&Marshal)); // mov eax, Marshal
    put({0xFF, 0xD0});                                          // call eax
    put({0x83, 0xC4, 0x08});                                    // add esp, 8
    put({0x59});                                                // pop ecx (return address)
    put({0x03, 0x25}); put32(reinterpret_cast<std::uint32_t>(&g_popped));
                                                                // add esp, [g_popped]
    put({0xFF, 0xE1});                                          // jmp ecx
    g_common = reinterpret_cast<std::uintptr_t>(g_code);
    g_commonWatched = reinterpret_cast<std::uintptr_t>(at);
    put({0x58});                                                // pop eax (entry)
    put({0xEB});                                                // jmp slow
    put({static_cast<std::uint8_t>(slow - (at + 1))});
    g_codeUsed = ((at - g_code) + 15) & ~std::size_t{15};
    return true;
}

void* MakeThunk(const std::uintptr_t target, const char* name, const bool watched,
                const bool direct) {
    if (g_entries >= kMaxEntries || g_codeUsed + kThunkSize > g_codeSize) return nullptr;
    const auto entry = static_cast<std::uint32_t>(g_entries++);
    g_targets[entry] = target;
    g_names[entry] = name;
    g_direct[entry] = direct;
    const std::uintptr_t common = watched ? g_commonWatched : g_common;
    std::uint8_t* thunk = g_code + g_codeUsed;
    thunk[0] = 0x68;
    std::memcpy(thunk + 1, &entry, 4);
    thunk[5] = 0xE9;
    const auto rel = static_cast<std::int32_t>(
        common - (reinterpret_cast<std::uintptr_t>(thunk) + kThunkSize));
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

// Redirects the executable's imports from dll (all of them, or only `only`).
unsigned int RedirectImports(const HMODULE executable, const char* dll, const char* only,
                             const bool watched = false, const bool direct = false) {
    const auto* base = reinterpret_cast<const std::uint8_t*>(executable);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    unsigned int redirected = 0;
    for (const auto* descriptor =
             reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
         descriptor->Name != 0; ++descriptor) {
        if (_stricmp(reinterpret_cast<const char*>(base + descriptor->Name), dll) != 0) continue;
        const auto* names =
            reinterpret_cast<const IMAGE_THUNK_DATA32*>(base + descriptor->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA32*>(
            const_cast<std::uint8_t*>(base) + descriptor->FirstThunk);
        for (std::size_t index = 0; names[index].u1.AddressOfData != 0; ++index) {
            if (IMAGE_SNAP_BY_ORDINAL32(names[index].u1.Ordinal)) continue;
            const auto* byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                base + names[index].u1.AddressOfData);
            if (only != nullptr &&
                std::strcmp(reinterpret_cast<const char*>(byName->Name), only) != 0) {
                continue;
            }
            void** slot = reinterpret_cast<void**>(&slots[index].u1.Function);
            void* thunk = MakeThunk(reinterpret_cast<std::uintptr_t>(*slot),
                                    reinterpret_cast<const char*>(byName->Name), watched, direct);
            if (thunk != nullptr && PatchPointer(slot, thunk)) ++redirected;
        }
    }
    return redirected;
}

} // namespace

bool Install(const HMODULE executable, const bool glu, std::wstring& error) {
    if (g_installed) return true;
    if (!EmitCommon()) {
        error = L"GL marshal: cannot allocate thunk memory";
        return false;
    }
    const unsigned int gl = RedirectImports(executable, "opengl32.dll", nullptr);
    // GLU calls GL itself (gluBuild2DMipmaps uploads into the texture bound on
    // the calling thread's context): left on the main thread it writes into
    // whatever the upload context had bound, swapping texture contents.
    // Watched: their calls are counted in and outside episodes. With glu off
    // they still run on the main thread (to reproduce the swapped textures).
    const unsigned int gluCalls = RedirectImports(executable, "glu32.dll", nullptr, true, !glu);
    // SDL_GL_SetSwapInterval acts on the calling thread's context (cdecl, but
    // with one argument the caller cleans up after a 0-byte "pop": fine).
    const unsigned int sdl = RedirectImports(executable, "SDL2.dll", "SDL_GL_SetSwapInterval");
    g_installed = true;
    log::Write(log::Level::info,
               L"GL marshal: " + std::to_wstring(gl) + L" OpenGL imports, " +
                   std::to_wstring(gluCalls) + (glu ? L" GLU imports" : L" GLU imports (not marshaled)") + L" and " + std::to_wstring(sdl) +
                   L" SDL GL call redirected.");
    return true;
}

void InstallGlew() noexcept {
    if (!g_installed || g_glewDone) return;
    g_glewDone = true;
    const HMODULE glew = GetModuleHandleW(L"glew32.dll");
    if (glew == nullptr) return;
    const auto* base = reinterpret_cast<const std::uint8_t*>(glew);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    const auto* exports =
        reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + directory.VirtualAddress);
    const auto* names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
    const auto* ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
    const auto* functions = reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions);
    unsigned int redirected = 0;
    for (DWORD index = 0; index < exports->NumberOfNames; ++index) {
        const char* name = reinterpret_cast<const char*>(base + names[index]);
        if (std::strncmp(name, "__glew", 6) != 0) continue;
        auto** variable =
            reinterpret_cast<void**>(const_cast<std::uint8_t*>(base) + functions[ordinals[index]]);
        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(*variable, &memory, sizeof(memory)) != sizeof(memory) ||
            memory.State != MEM_COMMIT ||
            (memory.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                               PAGE_EXECUTE_WRITECOPY)) == 0) {
            continue; // not a loaded function pointer
        }
        void* thunk = MakeThunk(reinterpret_cast<std::uintptr_t>(*variable), name, false, false);
        if (thunk != nullptr && PatchPointer(variable, thunk)) ++redirected;
    }
    log::Write(log::Level::info,
               L"GL marshal: " + std::to_wstring(redirected) + L" GLEW pointers redirected.");
}

bool Installed() noexcept {
    return g_installed;
}

void SetMainThread() noexcept {
    g_mainThread = GetCurrentThreadId();
}

void SetRunner(void (*run)(void (*)(void*), void*)) noexcept {
    g_run = run;
}

void Enter() noexcept {
    if (g_active == 0) ++g_episodes;
    g_active = 1;
}

void Leave() noexcept {
    g_active = 0;
}

bool Active() noexcept {
    return g_active != 0;
}

bool TakeMainCalledGl() noexcept {
    if (!g_installed) return true; // unknown: assume it did
    return InterlockedExchange8(&g_mainCalled, 0) != 0;
}

std::uint32_t MarshaledCalls() noexcept {
    return g_marshaled;
}

std::uint32_t Episodes() noexcept {
    return g_episodes;
}

std::wstring Summary() {
    // The most-called functions during episodes, and every watched one.
    std::uint32_t order[kMaxEntries];
    std::size_t count = 0;
    for (std::size_t entry = 0; entry < g_entries; ++entry) {
        if (g_inEpisode[entry] != 0 || g_outside[entry] != 0) order[count++] = static_cast<std::uint32_t>(entry);
    }
    std::sort(order, order + count, [](const std::uint32_t a, const std::uint32_t b) {
        return g_inEpisode[a] + g_outside[a] > g_inEpisode[b] + g_outside[b];
    });
    std::wstring text;
    for (std::size_t index = 0; index < count && index < 40; ++index) {
        const std::uint32_t entry = order[index];
        const char* name = g_names[entry] != nullptr ? g_names[entry] : "?";
        text += L" " + std::wstring(name, name + std::strlen(name)) + L"=" +
                std::to_wstring(g_inEpisode[entry]);
        if (g_outside[entry] != 0) text += L"/" + std::to_wstring(g_outside[entry]) + L" outside";
    }
    return text;
}

} // namespace atdd::gl_marshal
