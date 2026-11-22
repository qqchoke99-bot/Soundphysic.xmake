// Mean free path from diffuse chord lengths (RT Audio (Beta)).
//
// WHY THIS EXISTS
//
// Sabine's formula needs V/S. The older estimator reports `meanFreePath` as "the mean
// distance to the first surface a ray happens to hit", and then assumes a cube to recover
// V/S. That is a LOCAL quantity, and it fails badly when the listener is physically close
// to several surfaces at once - standing in a pit dug into a cave floor, or in a small gap
// inside a big cave. Measured on a 4x4x5 pit in a 40x20x40 cave:
//
//   true V/S = 4.938  ->  true mean free path 4V/S = 19.75 m
//   shipped estimate                              3.15 m   (-84%)
//
// Adding a pit to that cave changes the true V/S by 1.2%, so the reading should not move -
// but it collapsed by a factor of 4.2, and decay fell from 16.5 s to 3.0 s.
//
// The fix is the estimator Sabine already assumes. By the mean-chord theorem, the average
// chord length between two wall hits in a diffuse field equals 4V/S exactly. A ray that
// climbs out of the pit and crosses the cave contributes one long chord, so being close to
// a wall no longer caps the answer.
//
// Diffuse reflection matters as much as the chord average: with mirror bounces the rays
// stay trapped between the pit's four parallel walls and preferentially sample the pocket.
// A real sound field is diffuse, so a mirror-ray trajectory average is not sampling the
// volume the formula describes. Scattering the bounce direction is therefore correcting the
// ESTIMATOR's premise (Sabine already assumes a diffuse field) - it is not adding reverb,
// and it does not change how any reflection is rendered.
//
// Validated against hand-computed V and S (tools/rt_audio_sim/estimator_lab.cpp,
// mfp_lab.cpp, regress_lab.cpp, tune_lab.cpp). Result on ordinary rooms is a small
// correction in the right direction, because the old estimator was biased ~7% low
// everywhere, not only in pits.
#ifndef SPR_CHORD_MEAN_FREE_PATH_HPP
#define SPR_CHORD_MEAN_FREE_PATH_HPP

#include "spr/EnvironmentRaycaster.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace sprbedrock::spr {

// Cumulative state, so a measurement can be spread across ticks instead of costing one
// long walk. The decay smoothing in RoomAcousticController already hides per-tick
// movement, and accumulating means a listener who stands still converges instead of being
// pinned to whatever a single noisy walk produced.
struct ChordPathState {
    double chordSum = 0.0;        // metres, sum of all chord segments
    std::uint32_t chordCount = 0; // segments that contributed
    std::uint32_t rng = 0x9E3779B9u;
    bool primed = false;

    void reset() noexcept {
        chordSum = 0.0;
        chordCount = 0;
        primed = false;
    }

    // Fade old samples instead of dropping them. A hard reset would leave one tick with no
    // estimate at all, and falling back to the old local estimator for that tick would make
    // the tail audibly collapse every few metres of walking.
    void forget(double keep) noexcept {
        const double k = std::clamp(keep, 0.0, 1.0);
        chordSum *= k;
        chordCount = static_cast<std::uint32_t>(static_cast<double>(chordCount) * k);
    }

    bool hasSignal() const noexcept { return chordCount > 0; }

    // Plain arithmetic mean of the chord lengths. Weighting chords by their own length was
    // tried and is WRONG: sum(seg^2)/sum(seg) is a length-weighted mean, which favour
    // long chords and pushed a 40x20x40 cave to 25.8 m against a true 4V/S of 20.0 m.
    // The mean-chord theorem is about the arithmetic mean, so that is what is used.
    float meanFreePath() const noexcept {
        if (!hasSignal()) return 0.0f;
        const double v = chordSum / static_cast<double>(chordCount);
        return std::isfinite(v) ? static_cast<float>(std::clamp(v, 0.0, 400.0)) : 0.0f;
    }
};

namespace chord_detail {

// xorshift32: deterministic, and seeded per controller so a stationary listener gets the
// same sample set every tick rather than a value that wanders.
inline std::uint32_t nextRandom(std::uint32_t& state) noexcept {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

inline double unitRandom(std::uint32_t& state) noexcept {
    return static_cast<double>(nextRandom(state) >> 8) / 16777216.0;
}

// Cosine-weighted direction about `normal`: diffuse, but never into the surface.
inline Vec3 scatterAbout(Vec3 normal, std::uint32_t& rng) noexcept {
    const double u = unitRandom(rng);
    const double v = unitRandom(rng);
    const double theta = 6.283185307179586 * u;
    const double radius = std::sqrt(v);
    const double x = radius * std::cos(theta);
    const double y = radius * std::sin(theta);
    const double z = std::sqrt(std::max(0.0, 1.0 - v));

    const Vec3 up = std::abs(normal.y) > 0.9 ? Vec3{1.0, 0.0, 0.0} : Vec3{0.0, 1.0, 0.0};
    Vec3 tangent{normal.y * up.z - normal.z * up.y, normal.z * up.x - normal.x * up.z,
                 normal.x * up.y - normal.y * up.x};
    const double tangentLength = tangent.length();
    if (!(tangentLength > 1.0e-6) || !std::isfinite(tangentLength)) return normal;
    tangent = tangent * (1.0 / tangentLength);

    const Vec3 bitangent{tangent.y * normal.z - tangent.z * normal.y,
                         tangent.z * normal.x - tangent.x * normal.z,
                         tangent.x * normal.y - tangent.y * normal.x};
    const Vec3 dir = tangent * x + bitangent * y + normal * z;
    const double length = dir.length();
    if (!(length > 1.0e-6) || !std::isfinite(length)) return normal;
    return dir * (1.0 / length);
}

// Chord segments below this can be grazing slivers against a block corner and would drag
// the mean down; they are also too short to represent a path through the room.
inline constexpr double kMinChordMetres = 0.05;

}  // namespace chord_detail

// Walks `rays` diffuse paths for up to `bounces` segments each, accumulating chord lengths
// into `state`. Called every measurement tick, so a listener who stands still converges
// over a few seconds; a listener who moves gets the walk re-started by the caller.
inline void accumulateChordPaths(const IBlockWorld& world, Vec3 listener, ChordPathState& state,
                                 unsigned rays, unsigned bounces,
                                 unsigned maxCasts = 0xffffffffu) noexcept {
    using namespace chord_detail;
    if (rays == 0 || bounces == 0) return;
    if (!std::isfinite(listener.x) || !std::isfinite(listener.y) || !std::isfinite(listener.z))
        return;
    if (!state.primed) {
        state.rng = 0x9E3779B9u;
        state.primed = true;
    }

    const BlockPos listenerBlock{
        static_cast<int>(std::floor(listener.x)),
        static_cast<int>(std::floor(listener.y)),
        static_cast<int>(std::floor(listener.z)),
    };

    unsigned casts = 0;
    for (unsigned ray = 0; ray < rays; ++ray) {
        Vec3 origin = listener;
        Vec3 dir = detail::sphereDirection(ray, rays);
        for (unsigned bounce = 0; bounce < bounces; ++bounce) {
            // First leg reaches 96 m so a large cavern's far wall is reachable; later legs
            // stay shorter because they start at a wall, not at the listener.
            const double range = (bounce == 0) ? 96.0 : 48.0;
            if (casts >= maxCasts) return;
            ++casts;
            const RayHit hit = world.raycast(
                origin, origin + dir * range, bounce == 0 ? &listenerBlock : nullptr);
            if (!hit.hit) break;
            const double segment = (hit.point - origin).length();
            if (!std::isfinite(segment) || segment < kMinChordMetres) break;

            state.chordSum += segment;
            ++state.chordCount;

            const Vec3 normal = hit.normal;
            if (!(normal.length() > 1.0e-6)) break;
            dir = scatterAbout(normal, state.rng);
            origin = hit.point + normal * 0.02;
        }
    }
}

}  // namespace sprbedrock::spr

#endif  // SPR_CHORD_MEAN_FREE_PATH_HPP
