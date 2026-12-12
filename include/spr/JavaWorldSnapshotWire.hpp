// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once
// Source-only protocol for a future native -> Java immutable voxel snapshot.
// Has an opt-in Bedrock producer, but no transport or audio/permission path.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace sprbedrock::spr {
namespace java_snapshot {
constexpr std::uint32_t kMagic = 0x53505731u; // "SPW1"
constexpr std::uint32_t kVersion = 1;
constexpr int kMaxAxis = 128;
constexpr std::size_t kMaxCells = 262144;
constexpr std::int64_t kMaxCoordinate = 30000000;
enum class Cell : std::uint8_t { Unknown = 0, Air = 1, Solid = 2 };

struct Snapshot {
    std::uint64_t regionEpoch = 0;
    std::uint64_t capturedTick = 0;
    std::int32_t x = 0, y = 0, z = 0;
    std::int32_t sx = 0, sy = 0, sz = 0;
    // x fastest, then z, then y; cells must contain only values 0..2.
    std::vector<std::uint8_t> cells;
};

inline bool validExtent(std::int32_t origin, std::int32_t size) noexcept {
    return size > 0 && size <= kMaxAxis && origin >= -kMaxCoordinate &&
           static_cast<std::int64_t>(origin) + size <= kMaxCoordinate;
}
inline bool valid(const Snapshot& s) noexcept {
    if (s.regionEpoch == 0 || s.regionEpoch > INT64_MAX || s.capturedTick > INT64_MAX ||
        !validExtent(s.x, s.sx) || !validExtent(s.y, s.sy) || !validExtent(s.z, s.sz)) return false;
    const auto count = static_cast<std::size_t>(s.sx) * static_cast<std::size_t>(s.sy) *
                       static_cast<std::size_t>(s.sz);
    if (count > kMaxCells || s.cells.size() != count) return false;
    for (auto cell : s.cells) if (cell > static_cast<std::uint8_t>(Cell::Solid)) return false;
    return true;
}
// A future game-thread producer must explicitly report Unknown for unloaded,
// unavailable, or unsupported cells. Reject
// oversize requests before making any queries; never interpret unknown as air.
template <typename Sample>
inline bool capture(Snapshot& s, std::size_t queryLimit, Sample&& sample) {
    if (s.regionEpoch == 0 || s.regionEpoch > INT64_MAX || s.capturedTick > INT64_MAX ||
        !validExtent(s.x, s.sx) || !validExtent(s.y, s.sy) || !validExtent(s.z, s.sz)) return false;
    const auto count = static_cast<std::size_t>(s.sx) * static_cast<std::size_t>(s.sy) *
                       static_cast<std::size_t>(s.sz);
    if (count > kMaxCells || count > queryLimit) return false;
    std::vector<std::uint8_t> cells;
    cells.reserve(count);
    for (std::int32_t y = 0; y < s.sy; ++y)
        for (std::int32_t z = 0; z < s.sz; ++z)
            for (std::int32_t x = 0; x < s.sx; ++x) {
                const auto value = static_cast<std::uint8_t>(sample(s.x + x, s.y + y, s.z + z));
                if (value > static_cast<std::uint8_t>(Cell::Solid)) return false;
                cells.push_back(value);
            }
    s.cells.swap(cells);
    return true;
}
inline void write32(std::vector<std::uint8_t>& dst, std::uint32_t n) {
    for (int shift = 24; shift >= 0; shift -= 8) dst.push_back(static_cast<std::uint8_t>(n >> shift));
}
inline void write64(std::vector<std::uint8_t>& dst, std::uint64_t n) {
    for (int shift = 56; shift >= 0; shift -= 8) dst.push_back(static_cast<std::uint8_t>(n >> shift));
}
// Strong failure semantics: invalid input never overwrites the caller's last result.
inline bool encode(const Snapshot& s, std::vector<std::uint8_t>& out) {
    if (!valid(s)) return false;
    std::vector<std::uint8_t> bytes;
    bytes.reserve(52 + s.cells.size());
    write32(bytes, kMagic); write32(bytes, kVersion);
    write64(bytes, s.regionEpoch); write64(bytes, s.capturedTick);
    write32(bytes, static_cast<std::uint32_t>(s.x));
    write32(bytes, static_cast<std::uint32_t>(s.y));
    write32(bytes, static_cast<std::uint32_t>(s.z));
    write32(bytes, static_cast<std::uint32_t>(s.sx));
    write32(bytes, static_cast<std::uint32_t>(s.sy));
    write32(bytes, static_cast<std::uint32_t>(s.sz));
    write32(bytes, static_cast<std::uint32_t>(s.cells.size()));
    bytes.insert(bytes.end(), s.cells.begin(), s.cells.end());
    out.swap(bytes);
    return true;
}
// Ordered stream lifecycle controls. Send BEGIN before a region's first frame,
// END on unload, and a strictly newer BEGIN after any region change. Receiving
// peers must invalidate on disconnect; these are not authentication messages.
inline bool encodeRegionControl(std::uint64_t epoch, bool begin, std::vector<std::uint8_t>& out) {
    if (epoch == 0 || epoch > INT64_MAX) return false;
    std::vector<std::uint8_t> bytes;
    bytes.reserve(20);
    write32(bytes, 16);
    write32(bytes, begin ? 0x53505231u : 0x53504531u); // SPR1 / SPE1
    write32(bytes, 1);
    write64(bytes, epoch);
    out.swap(bytes);
    return true;
}
// Length-prefixed packet for a stream transport. This does not write to a
// socket; an eventual worker must handle partial writes, peer failure and timeouts.
inline bool encodeFrame(const Snapshot& s, std::vector<std::uint8_t>& out) {
    std::vector<std::uint8_t> payload;
    if (!encode(s, payload)) return false;
    std::vector<std::uint8_t> frame;
    frame.reserve(4 + payload.size());
    write32(frame, static_cast<std::uint32_t>(payload.size()));
    frame.insert(frame.end(), payload.begin(), payload.end());
    out.swap(frame);
    return true;
}
} // namespace java_snapshot
} // namespace sprbedrock::spr
