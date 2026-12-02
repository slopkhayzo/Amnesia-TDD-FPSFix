#pragma once

// Phase 0 frame trace: one row per rendered frame with the pass's tick work,
// the frame's parts, its present, and the time its interpolated content
// represents. Events come from the main thread only; rows go through a
// bounded single-producer ring to a writer thread (no file I/O in the frame).

#include <cstdint>
#include <string>

namespace atdd::frame_trace {

struct ClockInfo {
    bool valid = false;            // a usable interpolation sample
    std::uint64_t currentSerial = 0;
    std::uint64_t olderSerial = 0;
    std::uint64_t newerSerial = 0;
    double alpha = 0.0;
    double rawAlpha = 0.0;
    double delayTicks = 0.0;
    double contentQpcMs = 0.0;     // wall time (QPC ms) the content represents
    std::uint32_t sampleKind = 0;
};

[[nodiscard]] bool Initialize(const std::wstring& path, std::int64_t qpcFrequency,
                              std::wstring& error);
[[nodiscard]] bool Enabled() noexcept;

void TickBegin() noexcept;
void TickEnd() noexcept;
void OnDrawBegin() noexcept;
void OnDrawEnd() noexcept;
void RenderBegin(const ClockInfo& clock, std::int64_t entryQpc) noexcept;
void RenderEnd() noexcept;
void PostRenderEnd() noexcept;
// A swap of the frame drawn last (deferred by the engine, or early).
void SwapBegin() noexcept;
void SwapEnd(bool early) noexcept;
// A present that ran on the render thread, recorded afterwards (QPC counts).
void SwapAt(std::int64_t beginQpc, std::int64_t endQpc, bool early) noexcept;
// The render end of a frame drawn on the render thread, recorded afterwards.
void PendingRenderEnd(std::int64_t endQpc) noexcept;
// Render-thread waits inside the pending frame's job: upload fence, occlusion
// query reads (and how many reads).
void PendingRenderWaits(std::int64_t fenceQpc, std::int64_t queryQpc,
                        std::uint32_t queryReads) noexcept;
void SetSessionTick(std::uint64_t tick) noexcept;
// The clock state of the frame about to be presented (the last one drawn).
[[nodiscard]] bool PendingFrameClock(ClockInfo& clock) noexcept;

// Flushes and stops the writer (process exit).
void Shutdown() noexcept;

} // namespace atdd::frame_trace
