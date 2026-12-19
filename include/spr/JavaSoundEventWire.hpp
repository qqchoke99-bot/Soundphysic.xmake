// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once
#include "spr/JavaWorldSnapshotWire.hpp"
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace sprbedrock::spr::java_snapshot {
// Bridge identity is an opaque, non-reused token assigned by the eventual
// source owner, not an FMOD pointer, channel index, or OpenAL source ID.
enum class SoundEventKind : std::uint32_t { Listener = 1, SourceUpdate = 2, SourceStop = 3 };
struct SoundEvent {
    SoundEventKind kind{};
    std::uint64_t epoch = 0, tick = 0, sequence = 0, sourceToken = 0;
    double x = 0, y = 0, z = 0;
};
inline bool valid(const SoundEvent& event) noexcept {
    if (!event.epoch || event.epoch > INT64_MAX || event.tick > INT64_MAX ||
        !event.sequence || event.sequence > INT64_MAX || event.sourceToken > INT64_MAX)
        return false;
    const bool listener = event.kind == SoundEventKind::Listener;
    const bool update = event.kind == SoundEventKind::SourceUpdate;
    const bool stop = event.kind == SoundEventKind::SourceStop;
    if ((!listener && !update && !stop) || (listener != (event.sourceToken == 0))) return false;
    if (!std::isfinite(event.x) || !std::isfinite(event.y) || !std::isfinite(event.z)) return false;
    constexpr double kMaxPosition = 30000000.0;
    if (std::abs(event.x) >= kMaxPosition || std::abs(event.y) >= kMaxPosition ||
        std::abs(event.z) >= kMaxPosition) return false;
    return !stop || (event.x == 0 && event.y == 0 && event.z == 0);
}
inline void writeDouble(std::vector<std::uint8_t>& out, double value) {
    static_assert(sizeof(double) == sizeof(std::uint64_t), "requires 64-bit double");
    static_assert(std::numeric_limits<double>::is_iec559, "requires IEEE 754 double");
    std::uint64_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    write64(out, bits);
}
inline bool encodeSoundEventFrame(const SoundEvent& event, std::vector<std::uint8_t>& out) {
    if (!valid(event)) return false;
    std::vector<std::uint8_t> bytes;
    bytes.reserve(72);
    write32(bytes, 68); write32(bytes, 0x53505331u); // SPS1
    write32(bytes, 1); write32(bytes, static_cast<std::uint32_t>(event.kind));
    write64(bytes, event.epoch); write64(bytes, event.tick);
    write64(bytes, event.sequence); write64(bytes, event.sourceToken);
    writeDouble(bytes, event.x); writeDouble(bytes, event.y); writeDouble(bytes, event.z);
    out.swap(bytes);
    return true;
}
}
