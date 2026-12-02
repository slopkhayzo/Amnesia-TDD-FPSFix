#include "overlap.h"
#include "safe_read.h"

#include "logger.h"
#include "render_thread.h"
#include "rtti.h"

#include <MinHook.h>
#include <intrin.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace atdd::overlap {
namespace {

using OnTransformUpdateFn = void(__thiscall*)(void* callback, void* entity);
using RenderCallbackFn = void(__thiscall*)(void* callback, void* functions);
using EffectUpdateFn = void(__thiscall*)(void* renderer, float step);
using GetFrustumFn = void*(__thiscall*)(void* camera);
using UpdateDataFn = void(__thiscall*)(void* buffer, std::uint32_t types, bool indices);

constexpr std::size_t kCameraFrustumOffset = 0x354;
constexpr std::size_t kMaxGuards = 64;
constexpr std::size_t kThunkSize = 10;
// cLuxEffectRenderer's three lists (std::vector: begin at +0, end at +4), the
// same in the GOG build and the 2023 rebuild (from Reset/ClearRenderLists).
constexpr std::array<std::size_t, 3> kEffectListOffsets = {0x30, 0x40, 0x50};

// Classes whose deletion must wait for the frame in flight.
constexpr const char* kDeletionGuardClasses[] = {
    "cMeshEntity@hpl",       "cSubMeshEntity@hpl",       "cBillboard@hpl",
    "cParticleSystem@hpl",   "cParticleEmitter_UserData@hpl",
    "cLightPoint@hpl",       "cLightSpot@hpl",           "cLightBox@hpl",
    "cRopeEntity@hpl",       "cFogArea@hpl",             "cMaterial@hpl",
    "cMesh@hpl",             "cSDLTexture@hpl",          "cVertexBufferOGL_VBO@hpl",
    "cVertexBufferOGL_Array@hpl",
};
constexpr const char* kContainerClasses[] = {
    "cRenderableContainer_DynBoxTree@hpl",
    "cRenderableContainer_BoxTree@hpl",
};

bool g_installed = false;
void (*g_finishFrame)() noexcept = nullptr;
DWORD g_mainThread = 0;
std::atomic<bool> g_inFlight{false};
std::atomic<void*> g_frozenCamera{nullptr};
void* g_effectRenderer = nullptr;

// Effect lists (flash objects, enemy glow, focus outlines) are filled and
// cleared by the tick and drawn by cLuxEffectRenderer::RenderTrans from the
// render callback. At the post the plugin copies the renderer object and the
// three lists; an overlapped frame draws from that copy while the tick changes
// the live lists. The lists hold pointers to renderables (deletion-guarded).
using EffectRenderFn = void(__thiscall*)(void* renderer, void* functions);
EffectRenderFn g_effectRenderTrans = nullptr;
using MsizeFn = std::size_t(__cdecl*)(void*);
MsizeFn g_msize = nullptr;
constexpr std::size_t kEffectCopyMax = 0x400;
alignas(16) std::uint8_t g_effectCopy[kEffectCopyMax];
std::array<std::vector<std::uint8_t>, 3> g_effectLists;
bool g_effectsInCopy = false;
std::uint32_t g_effectFrames = 0;

std::array<std::uintptr_t, kMaxGuards> g_guardTargets{};
std::array<std::string, kMaxGuards> g_guardNames{};
std::array<std::uint32_t, kMaxGuards> g_guardWaits{};
std::size_t g_guardCount = 0;
std::uint8_t* g_code = nullptr;

OnTransformUpdateFn g_originalMoved = nullptr;
RenderCallbackFn g_originalPostSolid = nullptr;
RenderCallbackFn g_originalPostTranslucent = nullptr;
EffectUpdateFn g_originalEffectUpdate = nullptr;
GetFrustumFn g_originalGetFrustum = nullptr;

struct Moved {
    void* callback;
    void* entity;
};
std::vector<Moved> g_moved;

// Visibility and render-flag changes (OnVisibleChange / OnRenderFlagsChange,
// slots 0 and 1 of both trees' object callbacks; one folded function in the
// 2023 rebuild, two identical ones in the GOG build): they mark the object's
// tree node and every parent as needing a property update. The render thread
// reads and clears those marks and its tree rebuild frees and relinks nodes, so
// a tick write here can land in a freed node. Replayed after the frame.
using PropertyChangeFn = void(__thiscall*)(void* callback, void* object);
PropertyChangeFn g_originalPropertyChange[2] = {};
struct PropertyChange {
    void* callback;
    void* object;
    std::uint32_t slot;
};
std::vector<PropertyChange> g_propertyChanges;
std::uint32_t g_propertyChangesDeferred = 0;

// Vertex buffer uploads the main thread makes while a frame is in flight
// (lights updating their billboards' colour every tick): the render thread may
// be updating the same buffer object (halo fades), and two contexts writing one
// buffer at once is undefined. The CPU-side data is already written; the upload
// is replayed after the frame.
struct Upload {
    void* buffer;
    std::uint32_t types;
    bool indices;
};
UpdateDataFn g_originalUpdateData = nullptr;
std::vector<Upload> g_uploads;
std::uint32_t g_uploadsDeferred = 0;
std::uint32_t g_movedDeferred = 0;
std::uint32_t g_callbacksSkipped = 0;
std::uint32_t g_frozenFrustums = 0;

bool IsMain() noexcept {
    return GetCurrentThreadId() == g_mainThread;
}

void DropPendingParticles() noexcept;
bool g_guardDropsParticles[kMaxGuards] = {}; // deletion of a world's render container

std::uintptr_t __cdecl WaitGuard(const std::uint32_t slot, std::uintptr_t) {
    if (g_inFlight.load(std::memory_order_acquire) && IsMain() && g_finishFrame != nullptr) {
        ++g_guardWaits[slot];
        g_finishFrame();
    }
    if (g_guardDropsParticles[slot] && IsMain()) DropPendingParticles();
    return g_guardTargets[slot];
}

bool EmitStub() {
    g_code = static_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (g_code == nullptr) return false;
    const auto guard = reinterpret_cast<std::uint32_t>(&WaitGuard);
    const std::uint8_t stub[] = {
        0x9C, 0x60, 0xFF, 0x74, 0x24, 0x28, 0xFF, 0x74, 0x24, 0x28, 0xB8, 0, 0, 0, 0,
        0xFF, 0xD0, 0x83, 0xC4, 0x08, 0x89, 0x44, 0x24, 0x24, 0x61, 0x9D, 0xC3,
    };
    std::memcpy(g_code, stub, sizeof(stub));
    std::memcpy(g_code + 11, &guard, 4);
    return true;
}

bool PatchSlot(void* const* vtable, const std::size_t slot, void* replacement,
               void** original) {
    auto** entry = const_cast<void**>(vtable + slot);
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old)) return false;
    void* previous = InterlockedExchangePointer(entry, replacement);
    DWORD ignored = 0;
    VirtualProtect(entry, sizeof(void*), old, &ignored);
    if (original != nullptr) *original = previous;
    return true;
}

bool GuardSlot(void* const* vtable, const std::size_t slot, const std::string& name) {
    if (g_guardCount >= kMaxGuards) return false;
    const auto index = static_cast<std::uint32_t>(g_guardCount);
    std::uint8_t* thunk = g_code + 32 + index * kThunkSize;
    g_guardTargets[index] = reinterpret_cast<std::uintptr_t>(vtable[slot]);
    g_guardNames[index] = name;
    thunk[0] = 0x68;
    std::memcpy(thunk + 1, &index, 4);
    thunk[5] = 0xE9;
    const auto rel = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(g_code) -
                                               (reinterpret_cast<std::uintptr_t>(thunk) +
                                                kThunkSize));
    std::memcpy(thunk + 6, &rel, 4);
    FlushInstructionCache(GetCurrentProcess(), thunk, kThunkSize);
    if (!PatchSlot(vtable, slot, thunk, nullptr)) return false;
    ++g_guardCount;
    return true;
}

// The scalar deleting destructor tests its flag argument against 1 early on.
std::size_t FindDeletingDestructor(void* const* vtable) {
    static const std::uint8_t kFramed[] = {0xF6, 0x45, 0x08, 0x01};      // test [ebp+8],1
    static const std::uint8_t kFrameless[] = {0xF6, 0x44, 0x24, 0x08, 0x01}; // test [esp+8],1
    for (std::size_t slot = 0; slot < 8; ++slot) {
        const auto* code = static_cast<const std::uint8_t*>(vtable[slot]);
        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(code, &memory, sizeof(memory)) != sizeof(memory) ||
            (memory.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE | PAGE_EXECUTE_READWRITE |
                               PAGE_EXECUTE_WRITECOPY)) == 0) {
            continue;
        }
        for (std::size_t at = 0; at + 5 <= 0x40; ++at) {
            if (std::memcmp(code + at, kFramed, sizeof(kFramed)) == 0 ||
                std::memcmp(code + at, kFrameless, sizeof(kFrameless)) == 0) {
                return slot;
            }
        }
    }
    return SIZE_MAX;
}

std::atomic<std::uint32_t> g_movedOffMain{0};
std::uint32_t g_movedMainBusy = 0;
std::uintptr_t g_movedMainBusyCaller = 0;

void __fastcall MovedDetour(void* callback, void*, void* entity) {
    if (!IsMain()) {
        g_movedOffMain.fetch_add(1, std::memory_order_relaxed);
    } else if (!g_inFlight.load(std::memory_order_acquire) && render_thread::Busy()) {
        if (g_movedMainBusy++ == 0) {
            g_movedMainBusyCaller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
        }
    }
    if (g_inFlight.load(std::memory_order_acquire) && IsMain()) {
        if (g_moved.size() < g_moved.capacity()) {
            g_moved.push_back({callback, entity});
            ++g_movedDeferred;
            return;
        }
        g_finishFrame(); // list full: finish the frame, which also flushes it
    }
    g_originalMoved(callback, entity);
}

template <std::uint32_t Slot>
void __fastcall PropertyChangeDetour(void* callback, void*, void* object) {
    if (g_inFlight.load(std::memory_order_acquire) && IsMain()) {
        if (g_propertyChanges.size() < g_propertyChanges.capacity()) {
            g_propertyChanges.push_back({callback, object, Slot});
            ++g_propertyChangesDeferred;
            return;
        }
        g_finishFrame();
    }
    g_originalPropertyChange[Slot](callback, object);
}

void __fastcall UpdateDataDetour(void* buffer, void*, const std::uint32_t types,
                                 const bool indices) {
    if (g_inFlight.load(std::memory_order_acquire) && IsMain()) {
        for (Upload& upload : g_uploads) {
            if (upload.buffer == buffer) {
                upload.types |= types;
                upload.indices = upload.indices || indices;
                ++g_uploadsDeferred;
                return;
            }
        }
        if (g_uploads.size() < g_uploads.capacity()) {
            g_uploads.push_back({buffer, types, indices});
            ++g_uploadsDeferred;
            return;
        }
        g_finishFrame();
    }
    g_originalUpdateData(buffer, types, indices);
}

void __fastcall PostSolidDetour(void* callback, void*, void* functions) {
    if (g_inFlight.load(std::memory_order_acquire) && !IsMain()) {
        ++g_callbacksSkipped;
        return;
    }
    g_originalPostSolid(callback, functions);
}

void __fastcall PostTranslucentDetour(void* callback, void*, void* functions) {
    if (g_inFlight.load(std::memory_order_acquire) && !IsMain()) {
        // The player's and the debug handler's draws here are debug-only (no-ops
        // in the shipped game); the effect renderer draws from the post's copy.
        if (g_effectsInCopy && g_effectRenderTrans != nullptr) {
            g_effectRenderTrans(g_effectCopy, functions);
        }
        ++g_callbacksSkipped;
        return;
    }
    g_originalPostTranslucent(callback, functions);
}

void __fastcall EffectUpdateDetour(void* renderer, void*, const float step) {
    g_effectRenderer = renderer;
    g_originalEffectUpdate(renderer, step);
}

void* __fastcall GetFrustumDetour(void* camera, void*) {
    if (camera != nullptr && camera == g_frozenCamera.load(std::memory_order_acquire)) {
        ++g_frozenFrustums;
        return static_cast<std::uint8_t*>(camera) + kCameraFrustumOffset;
    }
    return g_originalGetFrustum(camera);
}

void* FindGetFrustum(const HMODULE executable) {
    // Engine code, identical in the GOG build and the 2023 rebuild.
    static const std::uint8_t kPattern[] = {
        0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x10, 0x56, 0x8B, 0xF1, 0x80, 0xBE, 0x54, 0x08, 0x00,
        0x00, 0x00, 0x0F, 0x84, 0xDC, 0x00, 0x00, 0x00, 0x53, 0x32, 0xDB, 0x38, 0x9E, 0x50,
        0x08, 0x00, 0x00, 0x74, 0x0F, 0x88, 0x9E, 0x50, 0x08, 0x00, 0x00, 0xC6, 0x86, 0x52,
        0x08, 0x00, 0x00, 0x01,
    };
    const auto* base = reinterpret_cast<const std::uint8_t*>(executable);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (unsigned int index = 0; index < nt->FileHeader.NumberOfSections; ++index) {
        if (std::memcmp(section[index].Name, ".text", 5) != 0) continue;
        const auto* text = base + section[index].VirtualAddress;
        const std::size_t size = section[index].Misc.VirtualSize;
        const std::uint8_t* match = nullptr;
        unsigned int matches = 0;
        for (std::size_t at = 0; at + sizeof(kPattern) <= size; ++at) {
            if (text[at] == 0x55 && std::memcmp(text + at, kPattern, sizeof(kPattern)) == 0) {
                match = text + at;
                ++matches;
            }
        }
        return matches == 1 ? const_cast<std::uint8_t*>(match) : nullptr;
    }
    return nullptr;
}

// cWorld::UpdateParticles (non-virtual): cWorld::Update logs each step with
// its source line; the particle step is "push 0xD4 (line 212); ... push
// "Particles"; ...; mov ecx, <world>; ...; call UpdateParticles", in the GOG
// build and the 2023 rebuild alike.
void* FindUpdateParticles(const HMODULE executable) {
    const auto* base = reinterpret_cast<const std::uint8_t*>(executable);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    const std::size_t imageSize = nt->OptionalHeader.SizeOfImage;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    const std::uint8_t* text = nullptr;
    std::size_t textSize = 0;
    for (unsigned int index = 0; index < nt->FileHeader.NumberOfSections; ++index) {
        if (std::memcmp(section[index].Name, ".text", 5) == 0) {
            text = base + section[index].VirtualAddress;
            textSize = section[index].Misc.VirtualSize;
        }
    }
    if (text == nullptr) return nullptr;
    // "\0Particles\0": the string, preceded by another string's terminator.
    static const char kName[] = "\0Particles";
    static const std::uint8_t kLine[] = {0x68, 0xD4, 0x00, 0x00, 0x00};
    void* found = nullptr;
    unsigned int matches = 0;
    for (std::size_t at = 0; at + sizeof(kName) <= imageSize; ++at) {
        if (base[at] != 0 || std::memcmp(base + at, kName, sizeof(kName)) != 0) continue;
        const auto stringVa =
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(base + at + 1));
        std::uint8_t push[5] = {0x68};
        std::memcpy(push + 1, &stringVa, 4);
        for (std::size_t code = 16; code + 80 <= textSize; ++code) {
            if (text[code] != 0x68 || std::memcmp(text + code, push, 5) != 0) continue;
            bool line = false;
            for (std::size_t back = 5; back <= 16; ++back) {
                if (std::memcmp(text + code - back, kLine, sizeof(kLine)) == 0) line = true;
            }
            if (!line) continue;
            for (std::size_t mov = code + 5; mov < code + 64; ++mov) {
                if (text[mov] != 0x8B || text[mov + 1] < 0xC8 || text[mov + 1] > 0xCF) continue;
                for (std::size_t call = mov + 2; call < mov + 14; ++call) {
                    if (text[call] != 0xE8) continue;
                    std::int32_t rel = 0;
                    std::memcpy(&rel, text + call + 1, 4);
                    const std::uint8_t* target = text + call + 5 + rel;
                    if (target >= text && target < text + textSize) {
                        found = const_cast<std::uint8_t*>(target);
                        ++matches;
                    }
                    break;
                }
                break;
            }
        }
    }
    return matches == 1 ? found : nullptr;
}

// The tick's particle step must not run while the frame in flight draws its
// scene: emitters build their vertices from the live particle arrays, which
// the step emits into, kills from and recycles (a particle read mid-update
// crashed the render thread, 2026-11-29). Waiting for the scene cost about
// 1 ms in most Nave ticks, so the step is postponed instead: it runs at the
// next particle step or between updater messages once the frame is done
// (particles feed nothing else in the game). A world being destroyed (its
// render containers are deleted) drops a postponed step.
using UpdateParticlesFn = void(__thiscall*)(void* world, float step);
UpdateParticlesFn g_originalUpdateParticles = nullptr;
HANDLE g_sceneDrawn = nullptr; // manual reset: set while no scene is being drawn
void* g_pendingWorld = nullptr;
std::vector<float> g_pendingSteps;
std::uint32_t g_particleStepsPostponed = 0;
std::uint32_t g_particleStepsDropped = 0;

bool SceneBeingDrawn() noexcept {
    return g_inFlight.load(std::memory_order_acquire) &&
           WaitForSingleObject(g_sceneDrawn, 0) != WAIT_OBJECT_0;
}

void DropPendingParticles() noexcept {
    g_particleStepsDropped += static_cast<std::uint32_t>(g_pendingSteps.size());
    g_pendingSteps.clear();
    g_pendingWorld = nullptr;
}

void RunPendingParticles() noexcept {
    if (g_pendingWorld == nullptr) return;
    void* const world = g_pendingWorld;
    g_pendingWorld = nullptr;
    for (const float step : g_pendingSteps) g_originalUpdateParticles(world, step);
    g_pendingSteps.clear();
}

void __fastcall UpdateParticlesDetour(void* world, void*, const float step) {
    if (!IsMain()) {
        g_originalUpdateParticles(world, step);
        return;
    }
    if (SceneBeingDrawn()) {
        if (g_pendingWorld != nullptr && g_pendingWorld != world) DropPendingParticles();
        g_pendingWorld = world;
        g_pendingSteps.push_back(step);
        ++g_particleStepsPostponed;
        return;
    }
    RunPendingParticles();
    g_originalUpdateParticles(world, step);
}

} // namespace

bool Install(const HMODULE executable, void (*finishFrame)() noexcept, std::wstring& error) {
    g_finishFrame = finishFrame;
    g_moved.reserve(16384);
    g_propertyChanges.reserve(16384);
    g_uploads.reserve(1024);
    if (!EmitStub()) {
        error = L"Overlap: cannot allocate guard thunks";
        return false;
    }

    std::wstring rttiError;
    unsigned int deletionGuards = 0;
    for (const char* name : kDeletionGuardClasses) {
        void* const* vtable = rtti::FindVtable(executable, name, rttiError);
        const std::size_t slot = vtable != nullptr ? FindDeletingDestructor(vtable) : SIZE_MAX;
        if (slot == SIZE_MAX || !GuardSlot(vtable, slot, std::string("delete ") + name)) {
            log::Write(log::Level::warning,
                       L"Overlap: no deletion guard for " +
                           std::wstring(name, name + std::strlen(name)));
            continue;
        }
        ++deletionGuards;
    }
    for (const char* name : kContainerClasses) {
        void* const* vtable = rtti::FindVtable(executable, name, rttiError);
        if (vtable == nullptr ||
            !GuardSlot(vtable, 1, std::string("add ") + name) ||
            !GuardSlot(vtable, 2, std::string("remove ") + name)) {
            error = L"Overlap: container guards: " + rttiError;
            return false;
        }
        // A world deletes its containers: a postponed particle step for it is dropped.
        const std::size_t slot = FindDeletingDestructor(vtable);
        const std::size_t index = g_guardCount;
        if (slot == SIZE_MAX || !GuardSlot(vtable, slot, std::string("delete ") + name)) {
            error = L"Overlap: no deletion guard for " + std::wstring(name, name + std::strlen(name));
            return false;
        }
        g_guardDropsParticles[index] = true;
    }
    {
        void* const* dynamicCallback =
            rtti::FindVtable(executable, "cDynBoxTreeObjectCallback@hpl", rttiError, 0);
        void* const* staticCallback =
            rtti::FindVtable(executable, "cRenderableContainerObjectCallback@hpl", rttiError, 0);
        // Both classes share the two functions (checked), whether folded or not.
        if (dynamicCallback == nullptr || staticCallback == nullptr ||
            staticCallback[0] != dynamicCallback[0] || staticCallback[1] != dynamicCallback[1]) {
            error = L"Overlap: container object callbacks: unexpected layout " + rttiError;
            return false;
        }
        g_originalPropertyChange[0] = reinterpret_cast<PropertyChangeFn>(dynamicCallback[0]);
        g_originalPropertyChange[1] = reinterpret_cast<PropertyChangeFn>(dynamicCallback[1]);
        void* const detours[2] = {reinterpret_cast<void*>(&PropertyChangeDetour<0>),
                                  reinterpret_cast<void*>(&PropertyChangeDetour<1>)};
        for (void* const* vtable : {dynamicCallback, staticCallback}) {
            for (std::size_t slot = 0; slot < 2; ++slot) {
                if (!PatchSlot(vtable, slot, detours[slot], nullptr)) {
                    error = L"Overlap: cannot patch a container object callback";
                    return false;
                }
            }
        }
    }
    // OnTransformUpdate is iEntityCallback's: the vftable of the base at offset 4
    // (the primary one, offset 0, holds the render-callback methods above).
    void* const* moved =
        rtti::FindVtable(executable, "cDynBoxTreeObjectCallback@hpl", rttiError, 4);
    if (moved != nullptr &&
        (moved[0] == reinterpret_cast<void*>(g_originalPropertyChange[0]) ||
         moved[0] == reinterpret_cast<void*>(g_originalPropertyChange[1]))) {
        error = L"Overlap: cDynBoxTreeObjectCallback: OnTransformUpdate not found";
        return false;
    }
    void* const* callbacks = rtti::FindVtable(executable, "cLuxDebugRenderCallback", rttiError);
    void* const* effects = rtti::FindVtable(executable, "cLuxEffectRenderer", rttiError);
    void* const* buffers = rtti::FindVtable(executable, "cVertexBufferOGL_VBO@hpl", rttiError);
    if (moved == nullptr || callbacks == nullptr || effects == nullptr || buffers == nullptr) {
        error = L"Overlap: " + rttiError;
        return false;
    }
    {
        // OnPostTranslucentDraw calls two draws; the effect renderer's
        // RenderTrans is a plain call in the 2023 rebuild and a tail jump in
        // the GOG build (picking the last call took the other one there).
        // Candidates are every call and tail-jump target up to the return;
        // RenderTrans is the one that tests [[arg] + 0x130] + 0x6C.
        const auto* code = static_cast<const std::uint8_t*>(callbacks[1]);
        const auto isRenderTrans = [](const std::uint8_t* body) {
            bool flags = false;
            bool test = false;
            for (std::size_t at = 0; at + 4 <= 0x40; ++at) {
                if (body[at] == 0x30 && body[at + 1] == 0x01 && body[at + 2] == 0x00 &&
                    body[at + 3] == 0x00) {
                    flags = true;
                }
                if (body[at] == 0x80 && body[at + 1] >= 0x78 && body[at + 1] <= 0x7F &&
                    body[at + 2] == 0x6C && body[at + 3] == 0x00) {
                    test = true;
                }
            }
            return flags && test;
        };
        std::uintptr_t found = 0;
        unsigned int matches = 0;
        for (std::size_t at = 0; at + 5 <= 0x60; ++at) {
            if (code[at] == 0xC2 && code[at + 1] == 0x04 && code[at + 2] == 0x00) break;
            if (code[at] != 0xE8 && code[at] != 0xE9) continue;
            std::int32_t rel = 0;
            std::memcpy(&rel, code + at + 1, 4);
            const auto target = reinterpret_cast<std::uintptr_t>(code + at + 5) + rel;
            if (safe_read::IsReadable(reinterpret_cast<const void*>(target), 0x44) &&
                isRenderTrans(reinterpret_cast<const std::uint8_t*>(target))) {
                found = target;
                ++matches;
            }
            if (code[at] == 0xE9) break; // a tail jump ends the function
            at += 4;
        }
        g_effectRenderTrans =
            matches == 1 ? reinterpret_cast<EffectRenderFn>(found) : nullptr;
        if (HMODULE crt = GetModuleHandleW(L"MSVCR100.dll")) {
            g_msize = reinterpret_cast<MsizeFn>(GetProcAddress(crt, "_msize"));
        }
        if (g_effectRenderTrans == nullptr || g_msize == nullptr) {
            error = L"Overlap: cLuxEffectRenderer::RenderTrans or _msize not found";
            return false;
        }
    }
    if (!PatchSlot(moved, 0, reinterpret_cast<void*>(&MovedDetour),
                   reinterpret_cast<void**>(&g_originalMoved)) ||
        !PatchSlot(callbacks, 0, reinterpret_cast<void*>(&PostSolidDetour),
                   reinterpret_cast<void**>(&g_originalPostSolid)) ||
        !PatchSlot(callbacks, 1, reinterpret_cast<void*>(&PostTranslucentDetour),
                   reinterpret_cast<void**>(&g_originalPostTranslucent)) ||
        !PatchSlot(effects, 6, reinterpret_cast<void*>(&EffectUpdateDetour),
                   reinterpret_cast<void**>(&g_originalEffectUpdate)) ||
        // iVertexBuffer::UpdateData (slot 7; checked: it loads GL_STATIC_DRAW_ARB)
        !PatchSlot(buffers, 7, reinterpret_cast<void*>(&UpdateDataDetour),
                   reinterpret_cast<void**>(&g_originalUpdateData))) {
        error = L"Overlap: cannot patch a vftable";
        return false;
    }

    void* getFrustum = FindGetFrustum(executable);
    if (getFrustum == nullptr) {
        error = L"Overlap: cCamera::GetFrustum: expected one signature match";
        return false;
    }
    MH_STATUS status = MH_CreateHook(getFrustum, reinterpret_cast<void*>(&GetFrustumDetour),
                                     reinterpret_cast<void**>(&g_originalGetFrustum));
    if (status == MH_OK) status = MH_QueueEnableHook(getFrustum);
    if (status != MH_OK) {
        error = L"Overlap: cCamera::GetFrustum hook failed";
        return false;
    }
    void* updateParticles = FindUpdateParticles(executable);
    g_sceneDrawn = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    g_pendingSteps.reserve(16);
    if (updateParticles == nullptr || g_sceneDrawn == nullptr) {
        error = L"Overlap: cWorld::UpdateParticles: expected one signature match";
        return false;
    }
    status = MH_CreateHook(updateParticles, reinterpret_cast<void*>(&UpdateParticlesDetour),
                           reinterpret_cast<void**>(&g_originalUpdateParticles));
    if (status == MH_OK) status = MH_QueueEnableHook(updateParticles);
    if (status != MH_OK) {
        error = L"Overlap: cWorld::UpdateParticles hook failed";
        return false;
    }
    g_installed = true;
    log::Write(log::Level::info,
               L"Overlap: " + std::to_wstring(deletionGuards) + L" deletion guards, " +
                   std::to_wstring(g_guardCount - deletionGuards) +
                   L" container guards, moved-object deferral, render callback skip, "
                   L"frozen camera frustum, particle steps postponed past the scene.");
    return true;
}

bool Installed() noexcept {
    return g_installed;
}

void SetMainThread() noexcept {
    g_mainThread = GetCurrentThreadId();
}

bool FrameInFlight() noexcept {
    return g_inFlight.load(std::memory_order_acquire);
}

void SetFrameInFlight(const bool inFlight, void* frozenCamera) noexcept {
    if (g_sceneDrawn != nullptr) {
        if (inFlight) {
            ResetEvent(g_sceneDrawn);
        } else {
            SetEvent(g_sceneDrawn);
        }
    }
    g_frozenCamera.store(inFlight ? frozenCamera : nullptr, std::memory_order_release);
    g_inFlight.store(inFlight, std::memory_order_release);
}

void SceneDrawn() noexcept {
    if (g_sceneDrawn != nullptr) SetEvent(g_sceneDrawn);
}

void RunDeferredParticles() noexcept {
    if (g_originalUpdateParticles == nullptr || !IsMain() || SceneBeingDrawn()) return;
    RunPendingParticles();
}

void FlushDeferredMoves() noexcept {
    for (const Moved& moved : g_moved) {
        g_originalMoved(moved.callback, moved.entity);
    }
    g_moved.clear();
    for (const PropertyChange& change : g_propertyChanges) {
        g_originalPropertyChange[change.slot](change.callback, change.object);
    }
    g_propertyChanges.clear();
    for (const Upload& upload : g_uploads) {
        g_originalUpdateData(upload.buffer, upload.types, upload.indices);
    }
    g_uploads.clear();
}

bool SnapshotEffects() noexcept {
    g_effectsInCopy = false;
    if (g_effectRenderer == nullptr || g_effectRenderTrans == nullptr) return false;
    const std::size_t size = g_msize(g_effectRenderer);
    if (size < 0x60 || size > kEffectCopyMax) return false;
    std::memcpy(g_effectCopy, g_effectRenderer, size);
    for (std::size_t list = 0; list < kEffectListOffsets.size(); ++list) {
        std::uint8_t* fields = g_effectCopy + kEffectListOffsets[list];
        std::uint8_t* first = nullptr;
        std::uint8_t* last = nullptr;
        std::memcpy(&first, fields, 4);
        std::memcpy(&last, fields + 4, 4);
        const std::size_t bytes = last > first ? static_cast<std::size_t>(last - first) : 0;
        std::vector<std::uint8_t>& copy = g_effectLists[list];
        copy.assign(first, first + bytes);
        std::uint8_t* begin = bytes != 0 ? copy.data() : nullptr;
        std::uint8_t* end = begin != nullptr ? begin + bytes : nullptr;
        std::memcpy(fields, &begin, 4);
        std::memcpy(fields + 4, &end, 4);
        std::memcpy(fields + 8, &end, 4);
        if (bytes != 0) g_effectsInCopy = true;
    }
    if (g_effectsInCopy) ++g_effectFrames;
    return true;
}

bool EffectListsEmpty() noexcept {
    const auto* renderer = static_cast<const std::uint8_t*>(g_effectRenderer);
    if (renderer == nullptr) return false;
    for (const std::size_t offset : kEffectListOffsets) {
        std::uint32_t begin = 0;
        std::uint32_t end = 0;
        std::memcpy(&begin, renderer + offset, 4);
        std::memcpy(&end, renderer + offset + 4, 4);
        if (begin != end) return false;
    }
    return true;
}

void* ComputeFrustum(void* camera) noexcept {
    return g_originalGetFrustum != nullptr ? g_originalGetFrustum(camera) : nullptr;
}

void DescribeForCrash(char* buffer, const unsigned int size) noexcept {
    std::snprintf(buffer, size,
                  "frames since the context moved %u (on render thread %d); "
                  "overlap: in flight %d, render busy %d, moved deferred %u, property changes "
                  "deferred %u, pending %u, off main "
                  "%u, main while busy %u (first rva 0x%IX), uploads deferred %u",
                  render_thread::FramesSinceMove(), render_thread::OwnsContext() ? 1 : 0,
                  g_inFlight.load() ? 1 : 0, render_thread::Busy() ? 1 : 0, g_movedDeferred,
                  g_propertyChangesDeferred,
                  static_cast<unsigned int>(g_moved.size()), g_movedOffMain.load(),
                  g_movedMainBusy,
                  g_movedMainBusyCaller == 0
                      ? 0
                      : g_movedMainBusyCaller -
                            reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)),
                  g_uploadsDeferred);
}

void Report() noexcept {
    if (!g_installed) return;
    std::wstring waits;
    for (std::size_t index = 0; index < g_guardCount; ++index) {
        if (g_guardWaits[index] == 0) continue;
        waits += L" " + std::wstring(g_guardNames[index].begin(), g_guardNames[index].end()) +
                 L"=" + std::to_wstring(g_guardWaits[index]);
    }
    log::Write(log::Level::info,
               L"Overlap: " + std::to_wstring(g_movedDeferred) + L" moved objects deferred, " +
                   std::to_wstring(g_propertyChangesDeferred) +
                   L" visibility/flag changes deferred, " +
                   std::to_wstring(g_uploadsDeferred) + L" buffer uploads deferred, " +
                   std::to_wstring(g_callbacksSkipped) + L" render callbacks skipped, " +
                   std::to_wstring(g_effectFrames) + L" overlapped frames with effects, " +
                   std::to_wstring(g_frozenFrustums) + L" frozen frustum reads, " +
                   std::to_wstring(g_particleStepsPostponed) + L" particle steps postponed (" +
                   std::to_wstring(g_particleStepsDropped) + L" dropped), " +
                   std::to_wstring(g_movedOffMain.load()) + L" moves off the main thread, " +
                   std::to_wstring(g_movedMainBusy) + L" main-thread moves while the render "
                   L"thread was busy (first from rva 0x" +
                   [] {
                       wchar_t hex[16];
                       swprintf_s(hex, L"%IX", g_movedMainBusyCaller == 0 ? 0 :
                                  g_movedMainBusyCaller -
                                      reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)));
                       return std::wstring(hex);
                   }() + L")" +
                   (waits.empty() ? std::wstring(L"; no guard waited.")
                                  : L"; waits:" + waits));
}

} // namespace atdd::overlap
