// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once
#include "spr/AcousticEvaluator.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace sprbedrock::spr {
// Experimental M1/M2 measurement only: not an SPP/SPR port or audio renderer.
// Paths sampled from each sound are separated by excess arrival time relative
// to the direct path; no measurement alone authorizes an audible wet send.
struct SourceReflectionPaths {
    std::uint32_t casts = 0, earlyCount = 0, lateCount = 0;
    double earlyExcessMeters = 0, lateExcessMeters = 0;
    // Accumulated bounded material weighting; not gain authorization.
    float earlyWeight = 0, lateWeight = 0;
    Vec3 firstArrivalDirection{};
};
inline SourceReflectionPaths measureSourceReflections(const IBlockWorld& world, Vec3 source,
                                                       Vec3 listener, std::uint32_t maxCasts) noexcept {
    SourceReflectionPaths out{};
    auto finite = [](Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) &&
        std::abs(p.x) < 30000000 && std::abs(p.y) < 30000000 && std::abs(p.z) < 30000000; };
    if (!world.queriesAvailable() || !finite(source) || !finite(listener) || maxCasts < 2) return out;
    const double direct = (listener - source).length();
    if (!std::isfinite(direct) || direct < 0.01 || direct > 64.0) return out;
    constexpr std::array<Vec3, 6> directions{{{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}}};
    const BlockPos sourceBlock{static_cast<int>(std::floor(source.x)),
                               static_cast<int>(std::floor(source.y)),
                               static_cast<int>(std::floor(source.z))};
    double early = 0, late = 0, best = 1e30;
    for (const Vec3 dir : directions) {
        if (out.casts + 2 > maxCasts || !world.queriesAvailable()) break;
        const RayHit hit = world.raycast(source, source + dir * 24.0, &sourceBlock);
        ++out.casts;
        if (!hit.hit || !finite(hit.point) || !finite(hit.normal)) continue;
        const Vec3 n = hit.normal.normalized();
        if (n.lengthSquared() < 0.9) continue;
        // Move outside the surface and do not ignore any voxel on the return
        // leg; an obstructed or unavailable return must not be treated as clear.
        const Vec3 origin = hit.point + n * 0.05;
        // A listener behind the hit face cannot receive this surface return.
        if ((listener - hit.point).dot(n) <= 0.05) continue;
        const RayHit back = world.raycast(origin, listener, nullptr);
        ++out.casts;
        if (back.hit || !world.queriesAvailable()) continue;
        const double length = (hit.point - source).length() + (listener - hit.point).length();
        if (!std::isfinite(length) || length + 1e-6 < direct) continue;
        const double excess = std::max(0.0, length - direct);
        const auto material = world.acousticsAtRayHit(hit.block, source, hit.point);
        const float weight = std::isfinite(material.reflectivity)
            ? std::clamp(material.reflectivity, 0.0f, 1.0f) : 0.0f;
        if (excess < 17.15) { ++out.earlyCount; early += excess; out.earlyWeight += weight; }
        else { ++out.lateCount; late += excess; out.lateWeight += weight; }
        if (length < best) { best = length; out.firstArrivalDirection = (hit.point - listener).normalized(); }
    }
    if (out.earlyCount) {
        out.earlyExcessMeters = early / out.earlyCount;
        out.earlyWeight /= out.earlyCount;
    }
    if (out.lateCount) {
        out.lateExcessMeters = late / out.lateCount;
        out.lateWeight /= out.lateCount;
    }
    return out;
}
}
