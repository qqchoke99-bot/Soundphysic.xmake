// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include "spr/AcousticEvaluator.hpp"
#include "spr/WedgeDiffraction.hpp"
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
    // Broadband level of the path: the UTD edge-diffraction gain (Phase 3,
    // spr/WedgeDiffraction.hpp) evaluated at the 500 Hz reference - one
    // transition-function gain per bend, measured against each edge's excess
    // path. Replaces the historical 0.30/0.20 * exp(-excess/12) constants;
    // the canonical on-edge limit is 0.5 (-6 dB) and deep detours fall off
    // with the Fresnel 1/sqrt(x) law. Invalid geometry fails closed to 0.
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
//
// Phase 3 adaptive search: candidate bends are ranked by their exact
// theoretical path length (pure arithmetic, zero casts) before any ray is
// cast, are tested cheapest-first, and the scan stops as soon as the
// remaining candidates cannot beat the best clear path (branch & bound:
// a candidate's legs are a lower bound on any path through it). The
// accepted path is therefore the globally shortest clear path - identical
// to the old exhaustive nested scan - while the common adjacent-gap case
// terminates after a handful of casts instead of the full allowance.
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
    const std::array<Vec3, 4> axes{lateral, lateral * -1.0, vertical, vertical * -1.0};

    // One-bend candidates: 2 radii x 4 axes, ranked by exact leg-1 length
    // (the lower bound on any path through the bend). Ties keep generation
    // order, which carries the directionOffset rotation.
    struct Cand {
        Vec3 bend{};
        double leg1 = 0.0;
        double len = 0.0;
        double ring = 0.0;
        unsigned order = 0;
    };
    std::array<Cand, 8> cands{};
    unsigned candCount = 0;
    for (double distance : {1.25, 2.5}) {
        for (std::size_t i = 0; i < axes.size(); ++i) {
            const Vec3 axis = axes[(i + directionOffset) % axes.size()];
            const Vec3 bend = face + axis * distance;
            const double leg1 = (bend - source).length();
            const double len = leg1 + (listener - bend).length();
            if (!std::isfinite(len)) continue;
            cands[candCount] = Cand{bend, leg1, len, distance, candCount};
            ++candCount;
        }
    }
    for (unsigned i = 1; i < candCount; ++i) {
        const Cand key = cands[i];
        unsigned j = i;
        while (j > 0 && (cands[j - 1].leg1 > key.leg1 ||
                         (cands[j - 1].leg1 == key.leg1 && cands[j - 1].order > key.order))) {
            cands[j] = cands[j - 1];
            --j;
        }
        cands[j] = key;
    }

    // Pending one-bend failures: their second leg was blocked, so they become
    // bend-1 candidates for the two-bend stage (the blocking hit supplies the
    // second face). leg1 stays the lower bound for their sub-paths.
    struct Pending {
        Vec3 bend{};
        Vec3 hit{};
        Vec3 normal{};
        double leg1 = 0.0;
    };
    std::array<Pending, 8> pending{};
    unsigned pendingCount = 0;

    double bestLen = direct * 2.5 + 2.0;
    for (unsigned ci = 0; ci < candCount; ++ci) {
        const Cand& c = cands[ci];
        // Sorted by leg1: every remaining path (one- or two-bend) is at
        // least this long, so nothing left can beat the current best.
        if (c.leg1 >= bestLen) break;
        if (out.casts + 2 > maxCasts) return out;
        const RayHit first = world.raycast(source, c.bend, &sourceBlock);
        ++out.casts;
        if (!world.queriesAvailable()) { out.found = false; return out; }
        if (first.hit) continue;
        const RayHit second = world.raycast(c.bend, listener, nullptr);
        ++out.casts;
        if (!world.queriesAvailable()) { out.found = false; return out; }
        if (!second.hit) {
            if (c.len < bestLen) {
                bestLen = c.len;
                out.found = true;
                out.bend = out.firstBend = c.bend;
                out.bendCount = 1;
                const float excess = static_cast<float>(c.len - direct);
                out.transmission = cornerTransmission(excess);
                // Adjacent opening (1.25) -> 0.26 (~5.2 kHz), offset opening
                // (2.5) -> 0.21; monotone in how close the gap sits to the
                // direct line, never below the 0.16 historical floor.
                out.apertureCutoff = static_cast<float>(
                    0.16 + 0.10 * (1.25 / c.ring));
            }
            continue;
        }
        // The first bend is visible from the source, but its direct leg to
        // the listener hit another surface. Keep it (and that face) for the
        // two-bend stage; a clear second leg already proved this bend cannot
        // lead to a shorter path than its own one-bend length.
        if (finite(second.point) && finite(second.normal) && pendingCount < pending.size()) {
            const Vec3 n2 = second.normal.normalized();
            if (n2.lengthSquared() >= 0.5) {
                pending[pendingCount] = Pending{c.bend, second.point, n2, c.leg1};
                ++pendingCount;
            }
        }
    }

    // Two-bend stage: for each pending bend, rank its second-bend candidates
    // by exact total length and test cheapest-first, stopping when the
    // remaining candidates cannot beat the best path found anywhere.
    struct Sub {
        Vec3 bend2{};
        double total = 0.0;
        unsigned order = 0;
    };
    std::array<Sub, 8> subs{};
    for (unsigned pi = 0; pi < pendingCount; ++pi) {
        const Pending& p = pending[pi];
        if (p.leg1 >= bestLen) continue;
        const Vec3 side2 = std::abs(p.normal.y) > 0.5 ? Vec3{1, 0, 0}
                                                      : Vec3{-p.normal.z, 0, p.normal.x};
        const Vec3 up2 = std::abs(p.normal.y) > 0.5 ? Vec3{0, 0, 1} : Vec3{0, 1, 0};
        const Vec3 face2 = p.hit + p.normal * 0.05;
        const std::array<Vec3, 4> axes2{side2, side2 * -1.0, up2, up2 * -1.0};
        unsigned subCount = 0;
        for (double radius : {1.25, 2.5}) {
            for (std::size_t j = 0; j < axes2.size(); ++j) {
                const Vec3 axis2 = axes2[(j + directionOffset) % axes2.size()];
                const Vec3 bend2 = face2 + axis2 * radius;
                const double total = p.leg1 + (bend2 - p.bend).length() +
                                     (listener - bend2).length();
                if (!std::isfinite(total)) continue;
                subs[subCount] = Sub{bend2, total, subCount};
                ++subCount;
            }
        }
        for (unsigned i = 1; i < subCount; ++i) {
            const Sub key = subs[i];
            unsigned j = i;
            while (j > 0 && (subs[j - 1].total > key.total ||
                             (subs[j - 1].total == key.total && subs[j - 1].order > key.order))) {
                subs[j] = subs[j - 1];
                --j;
            }
            subs[j] = key;
        }
        for (unsigned si = 0; si < subCount; ++si) {
            const Sub& s = subs[si];
            if (s.total >= bestLen) break;
            if (out.casts + 2 > maxCasts) return out;
            const RayHit middle = world.raycast(p.bend, s.bend2, nullptr);
            ++out.casts;
            if (!world.queriesAvailable()) { out.found = false; return out; }
            if (middle.hit) continue;
            const RayHit last = world.raycast(s.bend2, listener, nullptr);
            ++out.casts;
            if (!world.queriesAvailable()) { out.found = false; return out; }
            if (last.hit) continue;
            bestLen = s.total;
            out.found = true;
            out.firstBend = p.bend;
            out.bend = s.bend2;
            out.bendCount = 2;
            // UTD cascade: each edge contributes one transition-function gain
            // against its own local excess path (edge 1 bends src->bend2
            // around bend1, edge 2 bends bend1->listener around bend2).
            const double s2 = (s.bend2 - p.bend).length();
            const double excessFirst =
                p.leg1 + s2 - (s.bend2 - source).length();
            const double excessSecond =
                s2 + (listener - s.bend2).length() - (listener - p.bend).length();
            out.transmission = cornerTransmission2(static_cast<float>(excessFirst),
                                                  static_cast<float>(excessSecond));
            // Two corners lose more treble than one: hold the historical
            // floor rather than brightening.
            out.apertureCutoff = 0.16f;
        }
    }
    return out;
}

} // namespace sprbedrock::spr
