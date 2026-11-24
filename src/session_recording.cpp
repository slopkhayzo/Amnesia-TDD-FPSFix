#include "session_recording.h"

#include <cmath>
#include <cstring>

namespace atdd::session {
namespace {

// Per tick: mouseX, mouseY, modState, markers (4 x 4), camera valid + 3 pad,
// camera (5 x 4), event count (u16) + 2 pad, then the events.
constexpr std::size_t kTickFixedSize = 16 + 4 + 20 + 4;
constexpr std::size_t kHeaderSize = sizeof(kMagic) + 16;

template <typename T>
void Put(std::vector<std::uint8_t>& out, const T& value) {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
    out.insert(out.end(), bytes, bytes + sizeof(T));
}

template <typename T>
T Get(const std::uint8_t* data) {
    T value{};
    std::memcpy(&value, data, sizeof(T));
    return value;
}

} // namespace

void AppendHeader(const Header& header, std::vector<std::uint8_t>& out) {
    out.insert(out.end(), kMagic, kMagic + sizeof(kMagic));
    Put(out, header.version);
    Put(out, header.tickRateHz);
    Put(out, header.eventSize);
    Put(out, header.flags);
}

void AppendTick(const TickInput& tick, std::vector<std::uint8_t>& out) {
    Put(out, tick.mouseX);
    Put(out, tick.mouseY);
    Put(out, tick.modState);
    Put(out, tick.markers);
    const std::uint8_t valid = tick.camera.valid ? 1U : 0U;
    Put(out, valid);
    const std::uint8_t pad[3] = {};
    out.insert(out.end(), pad, pad + 3);
    Put(out, tick.camera.x);
    Put(out, tick.camera.y);
    Put(out, tick.camera.z);
    Put(out, tick.camera.yaw);
    Put(out, tick.camera.pitch);
    const auto count = static_cast<std::uint16_t>(
        tick.events.size() > 0xFFFFU ? 0xFFFFU : tick.events.size());
    Put(out, count);
    out.insert(out.end(), pad, pad + 2);
    for (std::size_t index = 0; index < count; ++index) {
        out.insert(out.end(), tick.events[index].begin(), tick.events[index].end());
    }
}

ParseResult Parse(const std::uint8_t* data, const std::size_t size) {
    ParseResult result{};
    if (data == nullptr || size < kHeaderSize ||
        std::memcmp(data, kMagic, sizeof(kMagic)) != 0) {
        result.error = "not a recording (magic missing)";
        return result;
    }
    std::size_t offset = sizeof(kMagic);
    result.header.version = Get<std::uint32_t>(data + offset);
    result.header.tickRateHz = Get<std::uint32_t>(data + offset + 4);
    result.header.eventSize = Get<std::uint32_t>(data + offset + 8);
    result.header.flags = Get<std::uint32_t>(data + offset + 12);
    offset = kHeaderSize;
    if (result.header.version != kFormatVersion) {
        result.error = "unsupported recording version";
        return result;
    }
    if (result.header.eventSize != kSdlEventSize) {
        result.error = "unexpected SDL event size";
        return result;
    }
    while (offset < size) {
        if (size - offset < kTickFixedSize) {
            result.truncatedTail = true;
            break;
        }
        const std::uint8_t* record = data + offset;
        TickInput tick{};
        tick.mouseX = Get<std::int32_t>(record);
        tick.mouseY = Get<std::int32_t>(record + 4);
        tick.modState = Get<std::uint32_t>(record + 8);
        tick.markers = Get<std::uint32_t>(record + 12);
        tick.camera.valid = record[16] != 0;
        tick.camera.x = Get<float>(record + 20);
        tick.camera.y = Get<float>(record + 24);
        tick.camera.z = Get<float>(record + 28);
        tick.camera.yaw = Get<float>(record + 32);
        tick.camera.pitch = Get<float>(record + 36);
        const std::uint16_t count = Get<std::uint16_t>(record + 40);
        const std::size_t total = kTickFixedSize + count * kSdlEventSize;
        if (size - offset < total) {
            result.truncatedTail = true;
            break;
        }
        tick.events.resize(count);
        for (std::size_t index = 0; index < count; ++index) {
            std::memcpy(tick.events[index].data(),
                        record + kTickFixedSize + index * kSdlEventSize, kSdlEventSize);
        }
        result.ticks.push_back(std::move(tick));
        offset += total;
    }
    result.ok = true;
    return result;
}

std::int32_t KeyDownScancode(const SdlEventBytes& event) noexcept {
    const std::uint32_t type = Get<std::uint32_t>(event.data());
    const std::uint8_t repeat = event[13];
    if (type != kSdlKeyDown || repeat != 0) {
        return -1;
    }
    return Get<std::int32_t>(event.data() + 16);
}

float PositionDistance(const CameraSample& a, const CameraSample& b) noexcept {
    if (!a.valid || !b.valid) {
        return -1.0F;
    }
    const float dx = a.x - b.x;
    const float dy = a.y - b.y;
    const float dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

std::uint32_t TickSeed(const std::uint64_t sessionTick) noexcept {
    std::uint64_t value = sessionTick + 0x9E3779B97F4A7C15ULL;
    value = (value ^ (value >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    value = (value ^ (value >> 27U)) * 0x94D049BB133111EBULL;
    return static_cast<std::uint32_t>(value ^ (value >> 31U));
}

} // namespace atdd::session
