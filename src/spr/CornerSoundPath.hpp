// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include "spr/AcousticEvaluator.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace sprbedrock::spr {

struct CornerSoundPath {
    bool found = false;
    Vec3 bend{}; // last bend, nearest the listener
    Vec3 firstBend{};
    std::uint32_t bendCount = 0;
    float transmission = 0.0f;
    // Phase 2 aperture model: normalized lowpass cutoff (x * 20 kHz) for the
    // direct path squeezing through the opening this path found. It tracks
    // opening PROXIMITY, not a wave solution: a bend that clears at 1.25
    // blocks from the ray's wall-hit point means the gap sits right beside
    // the direct line (short excess path, treble survives), while a bend
    // that only clears at 2.5 blocks means the sound had to swing around a
    // far corner (duller), and two bends lose more. 0.16 is the historical
    // corner floor, so callers that ignore this field keep today's voicing
    // exactly, and no value here ever goes below that floor.
    float apertureCutoff = 0.16f;
    std::uint32_t casts = 0;
};

// Bounded one- or two-bend approximation, not wave simulation. Every
// segment must be explicitly clear; budget exhaustion cannot prove a path.
inline CornerSoundPath findCornerSoundPath(const IBlockWorld& world, Vec3 source,
                                           Vec3 listener, std::uint32_t maxCasts,
                                           std::uint32_t directionOffset = 0) noexcept {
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
    if (!world.queriesAvailable() || !wall.hit || !finite(wall.point) || !finite(wall.normal)) return out;

    // Sample just on the source-facing side of the obstacle, at increasing
    // lateral/vertical offsets. Candidates lying inside a block fail the second
    // leg (which deliberately does not ignore its starting voxel).
    const Vec3 normal = wall.normal.normalized();
    if (normal.lengthSquared() < 0.5) return out;
    const Vec3 lateral = std::abs(normal.y) > 0.5 ? Vec3{1, 0, 0} : Vec3{-normal.z, 0, normal.x};
    const Vec3 vertical = std::abs(normal.y) > 0.5 ? Vec3{0, 0, 1} : Vec3{0, 1, 0};
    const Vec3 face = wall.point + normal * 0.05;
    double best = direct * 2.5 + 2.0;
    const std::array<Vec3, 4> axes{lateral, lateral * -1.0, vertical, vertical * -1.0};
    for (double distance : {1.25, 2.5}) {
        for (std::size_t i = 0; i < axes.size(); ++i) {
            const Vec3 axis = axes[(i + directionOffset) % axes.size()];
            if (out.casts + 2 > maxCasts) return out;
            const Vec3 bend = face + axis * distance;
            const double length = (bend - source).length() + (listener - bend).length();
            if (!std::isfinite(length) || length >= best) continue;
            const RayHit first = world.raycast(source, bend, &sourceBlock);
            ++out.casts;
            if (!world.queriesAvailable()) { out.found = false; return out; }
            if (first.hit) continue;
            const RayHit second = world.raycast(bend, listener, nullptr);
            ++out.casts;
            if (!world.queriesAvailable()) { out.found = false; return out; }
            if (!second.hit) {
                best = length;
                out.found = true;
                out.bend = out.firstBend = bend;
                out.bendCount = 1;
                out.transmission = static_cast<float>(0.30 * std::exp(-(length - direct) / 12.0));
                // Adjacent opening (1.25) -> 0.26 (~5.2 kHz), offset opening
                // (2.5) -> 0.21; monotone in how close the gap sits to the
                // direct line, never below the 0.16 historical floor.
                out.apertureCutoff = static_cast<float>(
                    0.16 + 0.10 * (1.25 / distance));
                continue;
            }
            // The first bend is visible from the source, but its direct leg to
            // the listener hit another surface. Probe around that second face.
            if (!finite(second.point) || !finite(second.normal)) continue;
            const Vec3 n2 = second.normal.normalized();
            if (n2.lengthSquared() < 0.5) continue;
            const Vec3 side2 = std::abs(n2.y) > 0.5 ? Vec3{1,0,0} : Vec3{-n2.z,0,n2.x};
            const Vec3 up2 = std::abs(n2.y) > 0.5 ? Vec3{0,0,1} : Vec3{0,1,0};
            const Vec3 face2 = second.point + n2 * 0.05;
            const std::array<Vec3, 4> axes2{side2, side2 * -1.0, up2, up2 * -1.0};
            for (double radius : {1.25, 2.5}) {
                for (std::size_t j = 0; j < axes2.size(); ++j) {
                    const Vec3 axis2 = axes2[(j + directionOffset) % axes2.size()];
                    if (!world.queriesAvailable()) { out.found = false; return out; }
                    if (out.casts + 2 > maxCasts) return out;
                    const Vec3 bend2 = face2 + axis2 * radius;
                    const double total = (bend-source).length() + (bend2-bend).length() +
                                         (listener-bend2).length();
                    if (!std::isfinite(total) || total >= best) continue;
                    const RayHit middle = world.raycast(bend, bend2, nullptr);
                    ++out.casts;
                    if (!world.queriesAvailable()) { out.found = false; return out; }
                    if (middle.hit) continue;
                    const RayHit last = world.raycast(bend2, listener, nullptr);
                    ++out.casts;
                    if (!world.queriesAvailable()) { out.found = false; return out; }
                    if (last.hit) continue;
                    best = total;
                    out.found = true;
                    out.firstBend = bend;
                    out.bend = bend2;
                    out.bendCount = 2;
                    // Extra bend is quieter; never exceed the one-bend gain.
                    out.transmission = static_cast<float>(0.20 * std::exp(-(total-direct)/12.0));
                    // Two corners lose more treble than one: hold the
                    // historical floor rather than brightening.
                    out.apertureCutoff = 0.16f;
                }
            }
        }
    }
    return out;
}

} // namespace sprbedrock::spr
