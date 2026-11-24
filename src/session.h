#pragma once

// Test sessions (plan Phase 1): load a save from the main menu, record or
// replay the simulation's input per tick, seed rand() per tick, compare the
// camera with the recording, and quit. Everything here runs on the game's
// main thread, called from the engine hooks in telemetry.cpp.

#include "camera_interpolation.h"
#include "config.h"

#include <Windows.h>

#include <cstdint>
#include <string>

namespace atdd::session {

[[nodiscard]] bool Active() noexcept;
// Ticks completed since the session started (0 before it runs).
[[nodiscard]] std::uint64_t CurrentTick() noexcept;

// Before MH_Initialize: resolve targets, read the recording, open outputs.
[[nodiscard]] bool Prepare(HMODULE executable, const config::SessionSettings& settings,
                           std::wstring& error);
// After MH_Initialize: create and queue the inline hooks.
[[nodiscard]] bool QueueHooks(std::wstring& error);
// After the queued hooks are applied: patch the game's SDL imports.
[[nodiscard]] bool PatchImports(HMODULE executable, std::wstring& error);

void OnEngine(void* engine) noexcept;
void OnEngineExit() noexcept;
void OnTickBegin() noexcept;
void OnTickEnd(const camera::Pose* pose) noexcept;
// End of cMouseSDL::Update: the counts the tick will read are at +0x30/+0x34.
void OnMouseUpdated(void* mouse) noexcept;

} // namespace atdd::session
