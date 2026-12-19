// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once
// World-space collision-shape AABB conversion for the audited Bedrock
// per-block shape collector. Input boxes are 24-byte records of six floats
// {min.x, min.y, min.z, max.x, max.y, max.z} in world coordinates, exactly
// as the collector pushes them into its output vector. Output boxes are local
// voxel coordinates in [0,1] for spr::VoxelBox ray tests: each input is
// clipped to the queried voxel, so overlapping neighbour shapes shrink to
// the shared face region and non-overlapping shapes are dropped.
//
// Any non-finite or inverted input, a null out/count pair, zero capacity, or
// more overlapping boxes than capacity fails the whole query (returns false
// with *count == 0) so the caller keeps its conservative solid-cube fallback
// instead of trusting partial geometry.
#include "spr/VoxelShapeRay.hpp"

#include <cmath>
#include <cstddef>
#include <cstring>

namespace sprbedrock::spr {

// boxCount records of 24 bytes are read from worldBoxes (may be null only
// when boxCount == 0). cellOrigin is the integer voxel origin as doubles.
// On success *count holds the number of boxes overlapping the voxel, which
// never exceeds capacity.
inline bool clipWorldShapeBoxes(const void* worldBoxes, std::size_t boxCount,
                                const double cellOrigin[3], VoxelBox* out,
                                std::size_t capacity, std::size_t* count) noexcept {
    if (count) *count = 0;
    if (!count || !out || capacity == 0 || !cellOrigin ||
        (boxCount != 0 && !worldBoxes) ||
        !std::isfinite(cellOrigin[0]) || !std::isfinite(cellOrigin[1]) ||
        !std::isfinite(cellOrigin[2])) {
        return false;
    }
    const auto* bytes = static_cast<const unsigned char*>(worldBoxes);
    std::size_t kept = 0;
    for (std::size_t i = 0; i < boxCount; ++i) {
        float raw[6];
        std::memcpy(raw, bytes + i * 24, sizeof(raw));
        double lo[3];
        double hi[3];
        for (int axis = 0; axis < 3; ++axis) {
            const double boxMin = raw[axis];
            const double boxMax = raw[axis + 3];
            if (!std::isfinite(boxMin) || !std::isfinite(boxMax) || boxMin > boxMax) {
                if (count) *count = 0;
                return false; // corrupt game output → unknown, not a guess
            }
            // Exact clip to [origin, origin+1]; max/min keep the result inside
            // [0,1] after subtraction without a separate clamp.
            lo[axis] = boxMin > cellOrigin[axis] ? boxMin : cellOrigin[axis];
            hi[axis] = boxMax < cellOrigin[axis] + 1.0 ? boxMax : cellOrigin[axis] + 1.0;
        }
        if (!(lo[0] < hi[0] && lo[1] < hi[1] && lo[2] < hi[2])) continue;
        if (kept < capacity) {
            VoxelBox local{};
            local.min.x = lo[0] - cellOrigin[0];
            local.min.y = lo[1] - cellOrigin[1];
            local.min.z = lo[2] - cellOrigin[2];
            local.max.x = hi[0] - cellOrigin[0];
            local.max.y = hi[1] - cellOrigin[1];
            local.max.z = hi[2] - cellOrigin[2];
            out[kept] = local;
        }
        ++kept;
    }
    if (kept > capacity) {
        if (count) *count = 0;
        return false;
    }
    if (count) *count = kept;
    return true;
}

} // namespace sprbedrock::spr
