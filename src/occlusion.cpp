#include "occlusion.h"

#include "logger.h"
#include "render_thread.h"
#include "rtti.h"

#include <intrin.h>

#include <cstdint>
#include <cstring>
#include <string>

namespace atdd::occlusion {
namespace {

// cOcclusionQueryOGL: +4 mbResultsAreFetched, +8 mlLastSampleCount (both builds).
constexpr std::size_t kFetchedOffset = 4;
constexpr std::size_t kSampleCountOffset = 8;
constexpr unsigned int kVisibleSamples = 3; // cRenderSettings::mlSampleVisiblilityLimit default
// The CHC pass's call: noPair.mpQuery->FetchResults() with ebx = &noPair
// (cNodeOcclusionPair: +0 node, +4 query, +8 objects already rendered):
// mov ecx,[ebx+0Ch]; mov edx,[ecx]; mov eax,[edx+0Ch]; add ebx,8; call eax; test al,al
constexpr std::uint8_t kChcCall[] = {0x8B, 0x4B, 0x0C, 0x8B, 0x11, 0x8B, 0x42, 0x0C,
                                     0x83, 0xC3, 0x08, 0xFF, 0xD0, 0x84, 0xC0};
constexpr std::size_t kChcReturnOffset = 13; // after "call eax"

using FetchResultsFn = bool(__thiscall*)(void* query);
FetchResultsFn g_original = nullptr;
std::uintptr_t g_chcReturn = 0;
bool g_reuse = false;
std::int64_t g_deadline = 0; // QPC counts
std::int64_t g_frequency = 1;
DWORD g_thread = 0;
std::uint32_t g_frame = 1; // presented frames (render thread)

// Captured by the entry stub: the caller's ebx (the CHC pair at the CHC site).
void* g_ebx = nullptr;

struct Site {
    std::uintptr_t caller = 0;
    std::uint64_t calls = 0;
    std::uint64_t notReady = 0;
    std::uint64_t waited = 0;
    std::int64_t waitQpc = 0;
    std::int64_t maxWaitQpc = 0;
};
constexpr std::size_t kSites = 8;
Site g_sites[kSites];

struct Pending {
    void* query;
    std::int64_t since;
    bool counted; // counted in g_waitedForReal
};
constexpr std::size_t kPending = 4096; // power of two
Pending g_pending[kPending];

struct NodeRecord {
    void* node;
    std::uint32_t frame; // frame of the last real result
    bool visible;
};
constexpr std::size_t kNodes = 16384; // power of two
NodeRecord g_nodes[kNodes];

std::uint64_t g_answeredVisible = 0;
std::uint64_t g_answeredHidden = 0;
std::uint64_t g_waitedForReal = 0; // deadline passed, no recent result: waited

std::size_t Slot(const void* pointer, const std::size_t mask) noexcept {
    return (reinterpret_cast<std::uintptr_t>(pointer) >> 3) & mask;
}

NodeRecord* FindNode(void* node, const bool create) noexcept {
    std::size_t index = Slot(node, kNodes - 1);
    for (std::size_t probe = 0; probe < 16; ++probe, index = (index + 1) & (kNodes - 1)) {
        NodeRecord& record = g_nodes[index];
        if (record.node == node) return &record;
        if (record.node == nullptr) {
            if (!create) return nullptr;
            record.node = node;
            return &record;
        }
    }
    if (!create) return nullptr;
    NodeRecord& victim = g_nodes[Slot(node, kNodes - 1)];
    victim = {node, 0, false};
    return &victim;
}

Site* SiteFor(const std::uintptr_t caller) noexcept {
    for (Site& site : g_sites) {
        if (site.caller == caller) return &site;
        if (site.caller == 0) {
            site.caller = caller;
            return &site;
        }
    }
    return nullptr;
}

bool OnRenderThread() noexcept {
    if (g_thread == 0) g_thread = render_thread::ThreadId();
    return g_thread != 0 && GetCurrentThreadId() == g_thread;
}

bool __fastcall FetchResultsDetour(void* query, void*) {
    const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    void* const pair = g_ebx;
    const bool ready = g_original(query);
    if (!OnRenderThread()) return ready;

    Site* site = SiteFor(caller);
    if (site != nullptr) ++site->calls;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    Pending& pending = g_pending[Slot(query, kPending - 1)];
    const bool chc = caller == g_chcReturn && g_chcReturn != 0 && pair != nullptr;
    auto* const bytes = static_cast<std::uint8_t*>(query);

    if (ready) {
        if (pending.query == query) {
            const std::int64_t wait = now.QuadPart - pending.since;
            if (site != nullptr) {
                ++site->waited;
                site->waitQpc += wait;
                if (wait > site->maxWaitQpc) site->maxWaitQpc = wait;
            }
            pending.query = nullptr;
        }
        if (chc) {
            void* node = *static_cast<void**>(pair);
            std::uint32_t samples = 0;
            std::memcpy(&samples, bytes + kSampleCountOffset, sizeof(samples));
            if (NodeRecord* record = FindNode(node, true)) {
                record->frame = g_frame;
                record->visible = samples > kVisibleSamples;
            }
        }
        return true;
    }

    if (site != nullptr) ++site->notReady;
    if (pending.query != query) pending = {query, now.QuadPart, false};
    if (!g_reuse || !chc || now.QuadPart - pending.since < g_deadline) return false;

    // The deadline passed: answer from the node's history when it is recent.
    void* node = *static_cast<void**>(pair);
    const bool objectsRendered = static_cast<std::uint8_t*>(pair)[8] != 0;
    const NodeRecord* record = FindNode(node, false);
    bool visible = false;
    if (record != nullptr && record->frame + 1 >= g_frame) {
        visible = record->visible;
    } else if (objectsRendered) {
        visible = true; // a leaf drawn as visible last frame: keeping it is safe
    } else {
        if (!pending.counted) {
            ++g_waitedForReal;
            pending.counted = true;
        }
        return false;
    }
    const std::uint32_t samples = visible ? 1000u : 0u;
    std::memcpy(bytes + kSampleCountOffset, &samples, sizeof(samples));
    bytes[kFetchedOffset] = 1;
    ++(visible ? g_answeredVisible : g_answeredHidden);
    pending.query = nullptr;
    return true;
}

// Entry: keep the caller's ebx, then the C++ detour (same stack, ecx = query).
__declspec(naked) void FetchResultsStub() {
    __asm {
        mov g_ebx, ebx
        jmp FetchResultsDetour
    }
}

std::uintptr_t FindChcReturn(const HMODULE executable) noexcept {
    const auto* base = reinterpret_cast<const std::uint8_t*>(executable);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (unsigned int index = 0; index < nt->FileHeader.NumberOfSections; ++index) {
        if (std::memcmp(section[index].Name, ".text", 5) != 0) continue;
        const auto* text = base + section[index].VirtualAddress;
        const std::size_t size = section[index].Misc.VirtualSize;
        std::uintptr_t found = 0;
        unsigned int matches = 0;
        for (std::size_t at = 0; at + sizeof(kChcCall) <= size; ++at) {
            if (text[at] == 0x8B && std::memcmp(text + at, kChcCall, sizeof(kChcCall)) == 0) {
                found = reinterpret_cast<std::uintptr_t>(text + at + kChcReturnOffset);
                ++matches;
            }
        }
        return matches == 1 ? found : 0;
    }
    return 0;
}

} // namespace

void Install(const HMODULE executable, const bool reuse, const unsigned int deadlineUs) noexcept {
    if (g_original != nullptr) return;
    std::wstring error;
    void* const* vtable = rtti::FindVtable(executable, "cOcclusionQueryOGL@hpl", error);
    if (vtable == nullptr) {
        log::Write(log::Level::warning, L"Occlusion: cOcclusionQueryOGL not found: " + error);
        return;
    }
    // FetchResults: "cmp byte [esi+4], 0" (results already fetched) near its start.
    const auto* code = static_cast<const std::uint8_t*>(vtable[3]);
    bool recognized = false;
    for (std::size_t at = 0; at + 4 <= 0x10; ++at) {
        if (code[at] == 0x80 && code[at + 1] == 0x7E && code[at + 2] == kFetchedOffset &&
            code[at + 3] == 0x00) {
            recognized = true;
        }
    }
    if (!recognized) {
        log::Write(log::Level::warning, L"Occlusion: FetchResults not recognized; not hooked.");
        return;
    }
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    g_frequency = frequency.QuadPart;
    g_deadline = static_cast<std::int64_t>(deadlineUs) * g_frequency / 1'000'000;
    g_chcReturn = FindChcReturn(executable);
    g_reuse = reuse && g_chcReturn != 0;
    auto** entry = const_cast<void**>(vtable + 3);
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old)) return;
    g_original = reinterpret_cast<FetchResultsFn>(*entry);
    *entry = reinterpret_cast<void*>(&FetchResultsStub);
    VirtualProtect(entry, sizeof(void*), old, &old);
    if (reuse && g_chcReturn == 0) {
        log::Write(log::Level::warning,
                   L"Occlusion: the CHC call site was not found; results are not reused.");
    }
    log::Write(log::Level::info,
               std::wstring(L"Occlusion: FetchResults hooked") +
                   (g_reuse ? L"; late CHC results answered from the previous frame after " +
                                  std::to_wstring(deadlineUs) + L" us."
                            : L" (diagnostics only)."));
}

void OnPresent() noexcept {
    ++g_frame;
}

void Report() {
    if (g_original == nullptr) return;
    const double toMs = 1000.0 / static_cast<double>(g_frequency);
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    std::wstring text =
        L"Occlusion results by caller (rva: calls, not ready, waited, ms in all, max ms):";
    for (const Site& site : g_sites) {
        if (site.caller == 0) continue;
        wchar_t line[160];
        swprintf_s(line, L" 0x%IX%s: %llu, %llu, %llu, %.1f, %.2f;", site.caller - base,
                   site.caller == g_chcReturn ? L" (CHC)" : L"", site.calls, site.notReady,
                   site.waited, static_cast<double>(site.waitQpc) * toMs,
                   static_cast<double>(site.maxWaitQpc) * toMs);
        text += line;
    }
    if (g_reuse) {
        text += L" Reused: " + std::to_wstring(g_answeredVisible) + L" visible, " +
                std::to_wstring(g_answeredHidden) + L" hidden; " +
                std::to_wstring(g_waitedForReal) + L" waited for a real result.";
    }
    log::Write(log::Level::info, text);
}

} // namespace atdd::occlusion
