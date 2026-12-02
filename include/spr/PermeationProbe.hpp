// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "spr/AcousticEvaluator.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace sprbedrock::spr {

// Experimental SPP-inspired measurement only. Never used to authorize wet audio or
// change direct gain: Bedrock currently exposes solid voxels, not reliable collision
// bounds or Java explosion resistance. Partial blocks are approximated as full voxels.
struct PermeationMeasurement {
    bool complete = false;
    double solidDistance = 0.0;
    double weightedDistance = 0.0;
    unsigned casts = 0;
};

inline PermeationMeasurement measureVoxelPermeation(const IBlockWorld& world,
                                                    Vec3 from, Vec3 to,
                                                    unsigned maxCasts = 32) noexcept {
    PermeationMeasurement out;
    const auto finite = [](Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
    constexpr double coordinateLimit = 3.0e7;
    const auto inRange = [](Vec3 v) { return std::abs(v.x) <= coordinateLimit &&
        std::abs(v.y) <= coordinateLimit && std::abs(v.z) <= coordinateLimit; };
    if (!world.queriesAvailable() || !finite(from) || !finite(to) || !inRange(from) || !inRange(to)) return out;
    const Vec3 delta = to - from;
    const double length = delta.length();
    // Keep each cast within the distance used by the existing acoustic evaluator,
    // well below BedrockBlockWorld's voxel traversal cap.
    if (!std::isfinite(length) || length > 256.0) return out;
    if (length < 1.0e-6) { out.complete = true; return out; }
    const Vec3 dir = delta * (1.0 / length);
    constexpr double epsilon = 1.0e-5;
    double position = 0.0;
    maxCasts = std::min(maxCasts, 32u);
    while (position < length && out.casts < maxCasts) {
        const Vec3 start = from + dir * position;
        const RayHit hit = world.raycast(start, to, nullptr);
        ++out.casts;
        if (!hit.hit) { out.complete = true; return out; }
        if (!finite(hit.point)) return out;
        const double entry = (hit.point - from).dot(dir);
        if (!std::isfinite(entry) || entry < position - epsilon || entry > length + epsilon) return out;
        const Vec3 projected = from + dir * entry;
        if ((hit.point - projected).lengthSquared() > epsilon * epsilon) return out;
        const auto inside = [](double v, int cell) {
            return v >= static_cast<double>(cell) - epsilon &&
                   v <= static_cast<double>(cell) + 1.0 + epsilon;
        };
        if (!inside(hit.point.x, hit.block.x) || !inside(hit.point.y, hit.block.y) ||
            !inside(hit.point.z, hit.block.z)) return out;
        // Find where the ray exits the hit voxel, or the endpoint if it lies inside.
        double exit = length;
        const auto limit = [&](double origin, double direction, int cell) {
            if (std::abs(direction) < 1.0e-12) return;
            const double boundary = static_cast<double>(cell) + (direction > 0.0 ? 1.0 : 0.0);
            exit = std::min(exit, (boundary - origin) / direction);
        };
        limit(from.x, dir.x, hit.block.x);
        limit(from.y, dir.y, hit.block.y);
        limit(from.z, dir.z, hit.block.z);
        if (!std::isfinite(exit) || exit < entry - epsilon) return out;
        const double thickness = std::max(0.0, exit - std::max(position, entry));
        const float absorption = world.acousticsAtRayHit(hit.block, start, to).absorption;
        if (!std::isfinite(absorption)) return out;
        out.solidDistance += thickness;
        out.weightedDistance += thickness * std::clamp(static_cast<double>(absorption), 0.0, 10.0);
        if (exit >= length - epsilon) { out.complete = true; return out; }
        if (exit + epsilon <= position) return out;
        position = exit + epsilon;
    }
    return out; // A cast limit or invalid query is unknown, not a clear path.
}


// SPP-inspired attenuation: transmission = absorptionPerBlock ^ weightedDistance.
// SPP derives its coefficient from Java block data; this prototype uses SPZR's
// material profile instead. An invalid/incomplete measurement has no usable gain.
// Copyright (c) 2025 RedLifeDev (MIT); see assets/SPP-LICENSE.txt.
struct PermeationTransmission {
    bool valid = false;
    float gain = 0.0f;
};

inline PermeationTransmission estimatePermeationTransmission(
    const PermeationMeasurement& measurement, float absorptionPerBlock = 0.4f) noexcept {
    PermeationTransmission out;
    if (!measurement.complete || !std::isfinite(measurement.weightedDistance) ||
        measurement.weightedDistance < 0.0 || !std::isfinite(absorptionPerBlock) ||
        absorptionPerBlock < 0.0f || absorptionPerBlock > 1.0f) return out;
    // A clear path transmits fully, including when the coefficient is zero.
    const double gain = measurement.weightedDistance == 0.0 ? 1.0 :
        std::pow(static_cast<double>(absorptionPerBlock), measurement.weightedDistance);
    if (!std::isfinite(gain)) return out;
    out.valid = true;
    out.gain = static_cast<float>(std::clamp(gain, 0.0, 1.0));
    return out;
}

} // namespace sprbedrock::spr
