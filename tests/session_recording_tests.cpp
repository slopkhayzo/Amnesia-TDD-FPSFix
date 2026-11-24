#include "session_recording.h"

#include <cstring>
#include <iostream>
#include <set>
#include <string>

namespace {

int g_failures = 0;

void Expect(const bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++g_failures;
    }
}

atdd::session::SdlEventBytes KeyEvent(const std::uint32_t type, const std::int32_t scancode,
                                      const std::uint8_t repeat) {
    atdd::session::SdlEventBytes event{};
    std::memcpy(event.data(), &type, 4);
    event[12] = 1;      // pressed
    event[13] = repeat;
    std::memcpy(event.data() + 16, &scancode, 4);
    return event;
}

} // namespace

int main() {
    using namespace atdd::session;

    std::vector<std::uint8_t> bytes;
    AppendHeader(Header{}, bytes);
    TickInput first{};
    first.mouseX = -7;
    first.mouseY = 12;
    first.modState = 0x40;
    first.markers = 1;
    first.camera = {true, 1.5F, -2.0F, 3.25F, 0.5F, -0.25F};
    first.events.push_back(KeyEvent(kSdlKeyDown, kSdlScancodeF9, 0));
    first.events.push_back(KeyEvent(0x301, kSdlScancodeF9, 0));
    TickInput second{};
    AppendTick(first, bytes);
    AppendTick(second, bytes);

    ParseResult parsed = Parse(bytes.data(), bytes.size());
    Expect(parsed.ok, "a written recording parses");
    Expect(!parsed.truncatedTail, "a complete recording has no truncated tail");
    Expect(parsed.ticks.size() == 2, "both ticks are read back");
    if (parsed.ticks.size() == 2) {
        const TickInput& read = parsed.ticks[0];
        Expect(read.mouseX == -7 && read.mouseY == 12, "mouse counts round-trip");
        Expect(read.modState == 0x40 && read.markers == 1, "mod state and markers round-trip");
        Expect(read.camera.valid && read.camera.z == 3.25F && read.camera.pitch == -0.25F,
               "camera sample round-trips");
        Expect(read.events.size() == 2 && read.events[0] == first.events[0],
               "events round-trip byte for byte");
        Expect(parsed.ticks[1].events.empty() && !parsed.ticks[1].camera.valid,
               "an empty tick stays empty");
    }

    // A recording cut off inside the last record keeps the complete ticks.
    ParseResult cut = Parse(bytes.data(), bytes.size() - 5);
    Expect(cut.ok && cut.truncatedTail && cut.ticks.size() == 1,
           "a truncated tail is ignored, earlier ticks kept");

    std::vector<std::uint8_t> bad = bytes;
    bad[0] = 'X';
    Expect(!Parse(bad.data(), bad.size()).ok, "a wrong magic is rejected");

    Expect(KeyDownScancode(KeyEvent(kSdlKeyDown, kSdlScancodeF11, 0)) == kSdlScancodeF11,
           "a first key press reports its scancode");
    Expect(KeyDownScancode(KeyEvent(kSdlKeyDown, kSdlScancodeF11, 1)) == -1,
           "key repeats are not presses");
    Expect(KeyDownScancode(KeyEvent(0x301, kSdlScancodeF11, 0)) == -1,
           "key releases are not presses");

    CameraSample a{true, 0.0F, 0.0F, 0.0F, 0.0F, 0.0F};
    CameraSample b{true, 3.0F, 4.0F, 0.0F, 0.0F, 0.0F};
    Expect(PositionDistance(a, b) == 5.0F, "position distance");
    b.valid = false;
    Expect(PositionDistance(a, b) < 0.0F, "distance to an invalid sample is negative");

    std::set<std::uint32_t> seeds;
    for (std::uint64_t tick = 0; tick < 10000; ++tick) {
        seeds.insert(TickSeed(tick));
    }
    Expect(seeds.size() == 10000, "tick seeds are distinct");
    Expect(TickSeed(42) == TickSeed(42), "tick seeds are stable");

    if (g_failures == 0) {
        std::cout << "session_recording_tests: all checks passed\n";
    }
    return g_failures == 0 ? 0 : 1;
}
