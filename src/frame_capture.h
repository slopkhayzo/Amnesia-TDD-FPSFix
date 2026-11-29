#pragma once

// Burst capture for test sessions: the back buffer of N consecutive frames,
// read just before each present, saved as BMP with a CSV of each frame's
// tick and interpolation state. Comparing neighbours shows what moves between
// frames without a new tick (interpolated) and what moves only with a tick
// (stepping at 60 Hz). Readback stalls the frame; that is accepted while
// capturing.

#include <cstdint>
#include <string>

namespace atdd::frame_capture {

struct FrameInfo {
    std::uint64_t sessionTick = 0;
    std::uint64_t tickSerial = 0;     // completed ticks when the frame was drawn
    std::uint64_t olderSerial = 0;
    std::uint64_t newerSerial = 0;
    double alpha = 0.0;
    bool clockValid = false;
};

[[nodiscard]] bool Configure(const std::wstring& directory, std::uint64_t startTick,
                             unsigned int frames, unsigned int everyTicks,
                             std::wstring& error);
[[nodiscard]] bool Armed() noexcept;
// Called on the presenting thread right before the swap of a frame.
void BeforePresent(void* sdlWindow, const FrameInfo& info) noexcept;

} // namespace atdd::frame_capture
