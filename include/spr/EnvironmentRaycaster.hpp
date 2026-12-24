#pragma once

// Environment raycast: the og-SPR measurement, portable.
//
// This is the part of upstream SoundPhysics that actually looks at the world: cast a
// fan of rays out from the listener, see what they hit and how far away it is, and
// reduce that to a description of the space. Upstream does it against Java's
// BlockGetter; this does it against SPZR's IBlockWorld, so the same physics runs on any
// platform that can answer "what is at this block".
//
// Why this exists as a separate translation unit rather than inside the evaluator:
// the world interface (IBlockWorld) is the only thing that varies by platform, and it
// has been the one part we cannot get working on device (the engine's solid-block
// signature does not resolve). Keeping the raycast pure means it can be tested against
// a mock world, and it will start producing real numbers the moment any producer of
// IBlockWorld works - ours, a host helper, or a debug command. The reverb code never
// has to change again.
//
// Design notes that matter:
//   * Deterministic. Fibonacci-sphere directions, no RNG, so a given room always
//     measures the same and a regression is a regression rather than noise.
//   * Allocation-free and noexcept. Safe to call from the game thread.
//   * Bounded. A fixed ray count and a fixed max distance; cost is known in advance.

#include "spr/AcousticEvaluator.hpp"
#include "spr/EnvironmentProbe.hpp"

#include <cmath>
#include <cstdint>

namespace sprbedrock::spr {

struct RaycastSettings {
    // Rays per measurement. 32 Fibonacci-sphere rays by default
    // give dense, jitter-free mean free path and enclosure in irregular voxel caves.
    std::uint32_t rayCount = 32;
    // How far to look. Anything past this is treated as "escaped", i.e. outdoors.
    // 96 m matches the directional ring's horizontal range. The old 48 m cut
    // through the middle of real spaces: the reported world has 40-44 m caverns
    // whose far walls and corners sit at 49-96 m, so rays that would have hit
    // were counted as escaped - enclosure under-read (verified3dCave could drop
    // below its 0.78 gate), mean free path truncated, and the hit/escape
    // decision flip-flopped as the listener moved. Still below the 100 m
    // synthetic sky-room, so open-roof probes keep reading as open.
    float maxDistance = 96.0f;
    // Ignore the block the listener is standing in, which would otherwise always hit.
    bool ignoreListenerBlock = true;
    // A hit closer than this is almost certainly the listener's own block or a
    // floating grass sprite; counting it as a room boundary makes every space tiny.
    float minHitDistance = 0.75f;
};

namespace detail {

// Fibonacci sphere: evenly distributed directions, deterministic, no table.
inline Vec3 sphereDirection(std::uint32_t index, std::uint32_t count) noexcept {
    const double golden = 3.14159265358979323846 * (3.0 - std::sqrt(5.0));
    const double y = 1.0 - (2.0 * (static_cast<double>(index) + 0.5) / static_cast<double>(count));
    const double radius = std::sqrt(std::max(0.0, 1.0 - y * y));
    const double theta = golden * static_cast<double>(index);
    return Vec3{radius * std::cos(theta), y, radius * std::sin(theta)};
}

// Upstream's reflectivity is expressed relative to stone (stone 1.5, wood 0.4,
// wool 0.1). Sabine wants an absorption coefficient in 0..1. This maps one to the
// other monotonically and saturates at both ends:
//     wool 0.1 -> alpha ~0.66   (very absorbing)
//     wood 0.4 -> alpha ~0.37
//     stone 1.5 -> alpha ~0.05  (hard, rings)
inline float absorptionFromReflectivity(float reflectivity) noexcept {
    const float r = std::clamp(reflectivity, 0.02f, 2.0f);
    return std::clamp(0.80f * std::exp(-1.90f * r), 0.02f, 0.90f);
}

} // namespace detail

struct RaycastMeasurement {
    EnvironmentProbe probe;
    std::uint32_t raysCast = 0;
    std::uint32_t raysHit = 0;
    float meanHitDistance = 0.0f;
    float meanReflectivity = 0.0f;
};

// Measures the space around `listener`.
//
// The geometry model: the listener sits inside a cavity whose walls are, on average,
// `meanHitDistance` away. For such a cavity V/S = r/3, so Sabine reduces to
//     T60 = 0.161 * r / (3 * alpha)
// which is the honest result of this measurement - the tail depends on how far the
// walls are and how hard they are. Enclosure then scales it down for open spaces, where
// "the walls are far away" means "there are no walls", not "a big room".
inline RaycastMeasurement measureEnvironment(const IBlockWorld& world, Vec3 listener,
                                             const RaycastSettings& settings) noexcept {
    RaycastMeasurement out;
    const std::uint32_t count = std::clamp<std::uint32_t>(settings.rayCount, 4u, 200u);
    const float maxDistance = std::clamp(settings.maxDistance, 1.0f, 256.0f);
    if (!(maxDistance > 0.0f) || count == 0) return out;

    const BlockPos listenerBlock{static_cast<std::int32_t>(std::floor(listener.x)),
                                 static_cast<std::int32_t>(std::floor(listener.y)),
                                 static_cast<std::int32_t>(std::floor(listener.z))};

    double sumHitDistance = 0.0;
    double sumReflectivity = 0.0;
    std::uint32_t hits = 0;
    std::uint32_t upwardRays = 0;
    std::uint32_t upwardHits = 0;

    for (std::uint32_t i = 0; i < count; ++i) {
        const Vec3 dir = detail::sphereDirection(i, count);
        const Vec3 to = listener + dir * static_cast<double>(maxDistance);
        const bool upwardProbe = dir.y >= 0.35;
        if (upwardProbe) ++upwardRays;
        const RayHit hit = world.raycast(
            listener, to, settings.ignoreListenerBlock ? &listenerBlock : nullptr);
        ++out.raysCast;
        if (!hit.hit) continue;

        const double distance = (hit.point - listener).length();
        if (!std::isfinite(distance) || distance < settings.minHitDistance) continue;
        if (upwardProbe) ++upwardHits;

        // Upstream distinguishes a face that actually reflects from one that merely
        // collides. A non-sturdy face still proves the space is enclosed, so it counts
        // towards enclosure, but it must not be treated as stone when averaging
        // reflectivity - otherwise a room full of fences measures as a marble hall.
        const bool sturdy = world.sturdyFace(hit.block, hit.normal);
        const float blockReflectivity =
            sturdy ? world.reflectivity(hit.block) : 0.10f;  // soft/diffuse

        ++hits;
        sumHitDistance += std::min(distance, static_cast<double>(maxDistance));
        sumReflectivity += blockReflectivity;
    }

    out.raysHit = hits;

    const float openSky = upwardRays > 0
        ? 1.0f - static_cast<float>(upwardHits) / static_cast<float>(upwardRays)
        : 0.0f;
    const float enclosure = static_cast<float>(hits) / static_cast<float>(count);
    if (hits == 0) {
        // Every ray escaped. This is outdoors, and outdoors has no room.
        out.probe = EnvironmentProbe{};
        out.probe.valid = true;
        out.probe.enclosure = 0.0f;
        out.probe.openSky = openSky;
        out.probe.meanFreePath = maxDistance;
        out.probe.volume = 0.0f;
        out.probe.surfaceArea = 0.0f;
        out.meanHitDistance = maxDistance;
        return out;
    }

    const double meanDistance = sumHitDistance / static_cast<double>(hits);
    const float meanReflectivity = static_cast<float>(sumReflectivity / static_cast<double>(hits));
    const float r = static_cast<float>(meanDistance);

    EnvironmentProbe probe;
    probe.valid = true;
    probe.enclosure = enclosure;
    probe.openSky = openSky;
    probe.meanFreePath = r;
    probe.meanReflectivity = meanReflectivity;
    probe.meanAbsorption = detail::absorptionFromReflectivity(meanReflectivity);
    // A cavity of mean wall distance r: V/S = r/3, and the surface is a sphere of that
    // radius. Kept explicit so the numbers in the log are interpretable.
    probe.characteristicSize = r;
    probe.surfaceArea = 4.0f * 3.14159265f * r * r;
    probe.volume = probe.surfaceArea * (r / 3.0f);

    out.probe = probe;
    out.meanHitDistance = r;
    out.meanReflectivity = meanReflectivity;
    return out;
}

} // namespace sprbedrock::spr
