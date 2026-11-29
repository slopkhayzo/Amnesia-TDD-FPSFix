#pragma once

// Plan Phase 6: the next tick runs while the render thread draws the frame.
// Guards where the two meet, found through RTTI (virtual methods) and one
// signature (cCamera::GetFrustum):
// - deleting destructors of renderables and GPU resources, and container
//   adds and removes: the main thread waits for the frame in flight;
// - moved-object notifications (cDynBoxTreeObjectCallback) during the frame
//   are collected and delivered after it;
// - the game's render callbacks are skipped in frames whose effect lists were
//   empty at the handover (they draw nothing else in normal play);
// - cCamera::GetFrustum on the frame's camera returns the frustum computed at
//   the handover, on both threads, until the frame is finished.

#include <Windows.h>

#include <cstdint>
#include <string>

namespace atdd::overlap {

// finishFrame: main-thread function that waits for the frame in flight and
// does what has to follow it (restores, deferred notifications).
[[nodiscard]] bool Install(HMODULE executable, void (*finishFrame)() noexcept,
                           std::wstring& error);
[[nodiscard]] bool Installed() noexcept;
void SetMainThread() noexcept;

[[nodiscard]] bool FrameInFlight() noexcept;
// Main thread: a frame was posted (inFlight true) or has been finished.
void SetFrameInFlight(bool inFlight, void* frozenCamera) noexcept;
// Main thread, after the frame: deliver the collected moved-object updates.
void FlushDeferredMoves() noexcept;

// Effect renderer captured from its Update; true when its three lists are empty.
[[nodiscard]] bool EffectListsEmpty() noexcept;
// Main thread, at the post: copies the effect renderer and its lists for the
// frame about to be overlapped. False when the renderer is not known yet.
[[nodiscard]] bool SnapshotEffects() noexcept;
// Original cCamera::GetFrustum (computes when dirty).
[[nodiscard]] void* ComputeFrustum(void* camera) noexcept;

void Report() noexcept;
// Counters for the crash report (no allocation).
void DescribeForCrash(char* buffer, unsigned int size) noexcept;

} // namespace atdd::overlap
