#pragma once

// GL calls the main thread makes while the render thread owns the game's
// context (load screens, menus, frame buffer setup) run on the render thread
// instead of moving the context back: moving a GL context between threads can
// hang the NVIDIA driver in the first frame after the move (plan, 2026-11-26).
//
// Every OpenGL and GLU import of the game and every GLEW function pointer gets a
// thunk. Anything that calls GL on the caller's context must be covered: a
// call left out runs on the main thread's upload context instead (GLU did,
// and wrote mipmaps into whichever texture that context had bound).
// Outside a "marshal episode" a thunk costs one flag test and a jump; during an
// episode, calls from the main thread are run on the render thread (the main
// thread waits) with their stack arguments copied, and other threads' calls go
// straight through.

#include <Windows.h>

#include <cstdint>
#include <string>

namespace atdd::gl_marshal {

// Redirects the game's opengl32 and glu32 imports and SDL_GL_SetSwapInterval.
[[nodiscard]] bool Install(HMODULE executable, bool glu, std::wstring& error);
// Redirects GLEW's function pointers (after glewInit: at the first frame).
void InstallGlew() noexcept;
[[nodiscard]] bool Installed() noexcept;
void SetMainThread() noexcept;
// Runs fn(arg) on the render thread and waits (set by render_thread).
void SetRunner(void (*run)(void (*fn)(void*), void* arg)) noexcept;

// Main thread: GL calls from now on run on the render thread (until Leave).
void Enter() noexcept;
void Leave() noexcept;
[[nodiscard]] bool Active() noexcept;
// True when the main thread made GL calls on its upload context since the
// last call (true when not installed). Decides whether a frame needs a fence.
[[nodiscard]] bool TakeMainCalledGl() noexcept;
// Calls run on the render thread so far, and episodes.
[[nodiscard]] std::uint32_t MarshaledCalls() noexcept;
[[nodiscard]] std::uint32_t Episodes() noexcept;
// Main-thread calls per function: "name=inEpisodes[/N outside]" (outside counts
// only for watched imports: GLU).
[[nodiscard]] std::wstring Summary();

} // namespace atdd::gl_marshal
