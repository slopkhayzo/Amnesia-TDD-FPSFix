#pragma once

// Recorded test-session input: everything the 60 Hz simulation reads from
// input in one tick, plus the camera pose at the end of that tick for the
// divergence check. Pure data and (de)serialization; no engine access.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace atdd::session {

// SDL2's SDL_Event union is 56 bytes in every 2.x release.
inline constexpr std::size_t kSdlEventSize = 56;
inline constexpr std::uint32_t kFormatVersion = 1;
inline constexpr char kMagic[8] = {'A', 'T', 'D', 'D', 'R', 'E', 'C', '1'};

using SdlEventBytes = std::array<std::uint8_t, kSdlEventSize>;

struct CameraSample {
    bool valid = false;
    float x = 0.0F;
    float y = 0.0F;
    float z = 0.0F;
    float yaw = 0.0F;
    float pitch = 0.0F;
};

struct TickInput {
    std::int32_t mouseX = 0;      // relative counts handed to cMouseSDL
    std::int32_t mouseY = 0;
    std::uint32_t modState = 0;   // SDL_GetModState during the tick
    std::uint32_t markers = 0;    // F9 presses so far
    CameraSample camera{};        // after the tick
    std::vector<SdlEventBytes> events;
};

struct Header {
    std::uint32_t version = kFormatVersion;
    std::uint32_t tickRateHz = 60;
    std::uint32_t eventSize = static_cast<std::uint32_t>(kSdlEventSize);
    std::uint32_t flags = 0;
};

void AppendHeader(const Header& header, std::vector<std::uint8_t>& out);
void AppendTick(const TickInput& tick, std::vector<std::uint8_t>& out);

struct ParseResult {
    bool ok = false;
    Header header{};
    std::vector<TickInput> ticks;
    bool truncatedTail = false;   // a partial last record was ignored
    std::string error;
};

[[nodiscard]] ParseResult Parse(const std::uint8_t* data, std::size_t size);

// SDL2 constants the session needs (stable across 2.x).
inline constexpr std::uint32_t kSdlKeyDown = 0x300;
inline constexpr std::int32_t kSdlScancodeF9 = 66;
inline constexpr std::int32_t kSdlScancodeF11 = 68;

// Keydown scancode of an event, or -1 when it is not a first key press.
[[nodiscard]] std::int32_t KeyDownScancode(const SdlEventBytes& event) noexcept;

// Distance between two camera samples (position only), or -1 if either is invalid.
[[nodiscard]] float PositionDistance(const CameraSample& a, const CameraSample& b) noexcept;

// srand seed for a session tick; also used before the session's save load.
[[nodiscard]] std::uint32_t TickSeed(std::uint64_t sessionTick) noexcept;
inline constexpr std::uint32_t kLoadSeed = 0x41544444U;

} // namespace atdd::session
