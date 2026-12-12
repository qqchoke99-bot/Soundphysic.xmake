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
                                                       Vec3 listener, std::uint32_t maxCasts,
                                                       std::uint32_t directionOffset = 0) noexcept {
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
    for (std::size_t i = 0; i < directions.size(); ++i) {
        if (out.casts + 3 > maxCasts || !world.queriesAvailable()) break;
        const Vec3 dir = directions[(i + directionOffset % directions.size()) % directions.size()];
        const RayHit hit = world.raycast(source, source + dir * 24.0, &sourceBlock);
        ++out.casts;
        if (!hit.hit || !finite(hit.point) || !finite(hit.normal)) continue;
        const Vec3 n = hit.normal.normalized();
        if (n.lengthSquared() < 0.9) continue;
        // Mirror the listener across the sampled plane. Intersect the line
        // from the source to that image with the plane to find a candidate
        // specular point, rather than assuming the sampled hit reflects toward
        // the listener. The candidate must lie on the sampled voxel face.
        const double srcSide = (source - hit.point).dot(n);
        const double listenerSide = (listener - hit.point).dot(n);
        if (srcSide <= 0.05 || listenerSide <= 0.05) continue;
        const Vec3 image = listener - n * (2.0 * listenerSide);
        const Vec3 imageRay = image - source;
        const double denominator = imageRay.dot(n);
        if (!std::isfinite(denominator) || denominator >= -1e-9) continue;
        const double fraction = -srcSide / denominator;
        if (!std::isfinite(fraction) || fraction <= 0 || fraction >= 1) continue;
        const Vec3 point = source + imageRay * fraction;
        constexpr double tolerance = 1e-6;
        if (point.x < hit.block.x - tolerance || point.x > hit.block.x + 1.0 + tolerance ||
            point.y < hit.block.y - tolerance || point.y > hit.block.y + 1.0 + tolerance ||
            point.z < hit.block.z - tolerance || point.z > hit.block.z + 1.0 + tolerance) continue;
        // Stop before the surface and require both segments unobstructed. Do
        // not ignore the candidate voxel: other parts of a partial shape may
        // block either leg. Unavailable world data cannot prove visibility.
        const Vec3 origin = point + n * 0.05;
        const RayHit outward = world.raycast(source, origin, &sourceBlock);
        ++out.casts;
        if (outward.hit || !world.queriesAvailable()) continue;
        const RayHit back = world.raycast(origin, listener, nullptr);
        ++out.casts;
        if (back.hit || !world.queriesAvailable()) continue;
        const double length = (point - source).length() + (listener - point).length();
        if (!std::isfinite(length) || length + 1e-6 < direct) continue;
        const double excess = std::max(0.0, length - direct);
        const auto material = world.acousticsAtRayHit(hit.block, source, point);
        const float weight = std::isfinite(material.reflectivity)
            ? std::clamp(material.reflectivity, 0.0f, 1.0f) : 0.0f;
        if (excess < 17.15) { ++out.earlyCount; early += excess; out.earlyWeight += weight; }
        else { ++out.lateCount; late += excess; out.lateWeight += weight; }
        if (length < best) { best = length; out.firstArrivalDirection = (point - listener).normalized(); }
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
