#pragma once

// Phase 2 census: counts every call into the GL layer object
// (cLowLevelGraphicsSDL vftable), every OpenGL import of the game and every
// GLEW function pointer, by main-thread frame phase and by thread. Calls on
// the main thread outside the render and the present, and calls from other
// threads, also record up to four distinct callers. Written as CSV when the
// game's main loop ends. A development probe: each call pays a few dozen
// nanoseconds.

#include <Windows.h>

#include <cstdint>
#include <string>

namespace atdd::census {

enum class Phase : std::uint32_t {
    other = 0,
    tick,
    onDraw,
    render,
    postRender,
    present,
    count,
};

[[nodiscard]] bool Enabled() noexcept;
// iLowLevelGraphics method name of a vftable slot ("?" when unknown).
[[nodiscard]] const char* LowLevelSlotName(std::size_t slot) noexcept;
// Bootstrap thread: vftable and opengl32 imports.
[[nodiscard]] bool Install(HMODULE executable, const std::wstring& outputPath,
                           std::wstring& error);
// Main thread, first frame with a current context: GLEW pointers (set by
// glewInit) and the main thread's identity.
void OnFirstFrame() noexcept;
// The game's main thread (cEngine::Run); calls before this count as main.
void SetMainThread() noexcept;
void SetPhase(Phase phase) noexcept;
[[nodiscard]] Phase CurrentPhase() noexcept;
void Write() noexcept;
// Logs the last calls each thread made (for a stall).
void DumpRecent() noexcept;

} // namespace atdd::census
