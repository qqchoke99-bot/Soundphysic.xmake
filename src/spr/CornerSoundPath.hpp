// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include "spr/AcousticEvaluator.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace sprbedrock::spr {

struct CornerSoundPath {
    bool found = false;
    Vec3 bend{};
    float transmission = 0.0f;
    std::uint32_t casts = 0;
};

// A bounded one-bend approximation, not a full wave simulation. Both segments
// must be clear: never treat an exhausted budget or a blocked segment as a path.
inline CornerSoundPath findCornerSoundPath(const IBlockWorld& world, Vec3 source,
                                           Vec3 listener, std::uint32_t maxCasts) noexcept {
    CornerSoundPath out{};
    const auto finite = [](Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
    if (!world.queriesAvailable() || !finite(source) || !finite(listener) || maxCasts < 3)
        return out;
    constexpr double coordinateLimit = 3.0e7;
    if (std::abs(source.x) > coordinateLimit || std::abs(source.y) > coordinateLimit ||
        std::abs(source.z) > coordinateLimit || std::abs(listener.x) > coordinateLimit ||
        std::abs(listener.y) > coordinateLimit || std::abs(listener.z) > coordinateLimit) return out;
    const Vec3 delta = listener - source;
    const double direct = delta.length();
    if (!std::isfinite(direct) || direct < 1.0 || direct > 32.0) return out;
    const BlockPos sourceBlock{static_cast<int>(std::floor(source.x)),
                               static_cast<int>(std::floor(source.y)),
                               static_cast<int>(std::floor(source.z))};
    const RayHit wall = world.raycast(source, listener, &sourceBlock);
    ++out.casts;
    if (!wall.hit || !finite(wall.point) || !finite(wall.normal)) return out;

    // Sample just on the source-facing side of the obstacle, at increasing
    // lateral/vertical offsets. Candidates lying inside a block fail the second
    // leg (which deliberately does not ignore its starting voxel).
    const Vec3 normal = wall.normal.normalized();
    if (normal.lengthSquared() < 0.5) return out;
    const Vec3 lateral = std::abs(normal.y) > 0.5 ? Vec3{1, 0, 0} : Vec3{-normal.z, 0, normal.x};
    const Vec3 vertical = std::abs(normal.y) > 0.5 ? Vec3{0, 0, 1} : Vec3{0, 1, 0};
    const Vec3 face = wall.point + normal * 0.05;
    double best = direct * 2.5 + 2.0;
    for (double distance : {1.25, 2.5}) {
        for (Vec3 axis : {lateral, lateral * -1.0, vertical, vertical * -1.0}) {
            if (out.casts + 2 > maxCasts) return out;
            const Vec3 bend = face + axis * distance;
            const double length = (bend - source).length() + (listener - bend).length();
            if (!std::isfinite(length) || length >= best) continue;
            const RayHit first = world.raycast(source, bend, &sourceBlock);
            ++out.casts;
            if (first.hit) continue;
            const RayHit second = world.raycast(bend, listener, nullptr);
            ++out.casts;
            if (second.hit) continue;
            best = length;
            out.found = true;
            out.bend = bend;
            // Diffraction is audible but always weaker than direct sound.
            out.transmission = static_cast<float>(0.30 * std::exp(-(length - direct) / 12.0));
        }
    }
    return out;
}

} // namespace sprbedrock::spr
