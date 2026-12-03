#pragma once

// Plan Phase 3: the game's GL context on a render thread of its own, still
// serial. The main thread keeps a shared upload context (resource creation
// and buffer uploads in ticks need no change) and hands each scene render and
// each present to the render thread, waiting for it. A GL-layer call the main
// thread makes outside the safe list moves the context back first (serial
// fallback); after StableFrames clean frames it moves out again.

#include <Windows.h>

#include <cstdint>
#include <string>

namespace atdd::render_thread {

[[nodiscard]] bool Configure(HMODULE executable, unsigned int stableFrames,
                             std::wstring& error, bool finishOnMove = false,
                             unsigned int stressMoves = 0, unsigned int pumpWhileWaiting = 1,
                             bool hiddenUploadWindow = true, bool freshQueries = true);
[[nodiscard]] bool Enabled() noexcept;

// Main thread.
void SetMainThread() noexcept;
// Before the scene render: may move the context out after clean frames.
void BeforeFrame() noexcept;
[[nodiscard]] bool OwnsContext() noexcept;
// Runs fn(arg) on the render thread (fenced after the main thread's uploads
// when fenceUploads) and waits; inline when the main thread owns the context.
void Run(void (*fn)(void*), void* arg, bool fenceUploads) noexcept;
// Posts fn(arg) to the render thread without waiting (one job in flight; the
// next Run, Submit or WaitIdle waits for it). Inline when the main thread
// owns the context. Returns true when it was posted.
bool Submit(void (*fn)(void*), void* arg, bool fenceUploads = false) noexcept;
// Called on the main thread before the context moves back to it.
void SetBeforeMoveBack(void (*fn)() noexcept) noexcept;
// Called (main thread) when the watchdog finds the render thread stalled.
void SetOnStall(void (*fn)() noexcept) noexcept;
// Waits until the render thread has finished its job (main thread).
void WaitIdle() noexcept;
// True while a posted job has not finished (any thread; diagnostics).
[[nodiscard]] bool Busy() noexcept;
// Scene frames since the context last moved, and moves so far (diagnostics).
[[nodiscard]] unsigned int FramesSinceMove() noexcept;
// The render thread's id (0 before it starts).
[[nodiscard]] DWORD ThreadId() noexcept;
// [RenderThread] UploadSync (see render_thread.cpp).
void SetUploadSync(unsigned int mode) noexcept;
// QPC counts the render thread waited for upload fences since the last call.
[[nodiscard]] std::int64_t TakeFenceWaitQpc() noexcept;
void Shutdown() noexcept;

} // namespace atdd::render_thread
