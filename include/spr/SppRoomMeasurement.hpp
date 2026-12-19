#pragma once
// SPP-derived staged room-visibility & enhanced-Sabine adapter.
// Copyright (c) 2025 RedLifeDev (MIT).
// See assets/SPP-LICENSE.txt and docs/SPP-STAGE1.md for attribution and deviations.

#include "spr/DirectionalRoomAnalysis.hpp"
#include "spr/EnvironmentRaycaster.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace sprbedrock::spr {

namespace detail {

// Deterministic per-(ray, bounce) key so repeated measurements of the same
// geometry scatter identically: the room must not shimmer between 500 ms
// probe runs.
inline std::uint32_t scatterKey(unsigned ray, unsigned bounce) noexcept {
    std::uint32_t h = static_cast<std::uint32_t>(ray) * 0x9E3779B9u +
                      static_cast<std::uint32_t>(bounce) * 0x85EBCA6Bu +
                      0x51ED270Bu;
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    h ^= h >> 15;
    h *= 0x846CA68Bu;
    h ^= h >> 16;
    return h;
}

// Diffuse reflection (Phase 1 physics): rough materials scatter incident
// energy across a cosine-weighted hemisphere around the normal instead of
// mirroring it. `amount` blends scatter into the specular path (0 = exact
// mirror, the pre-feature behaviour). The result is normalized and, since
// both inputs have a positive normal component, always leaves the surface.
inline Vec3 scatterReflection(const Vec3& specular, const Vec3& normal,
                              std::uint32_t key, float amount) noexcept {
    if (!(amount > 0.0f) || !std::isfinite(amount)) return specular;
    // Orthonormal tangent frame around the normal.
    const Vec3 up = std::abs(normal.y) < 0.99f ? Vec3{0.0, 1.0, 0.0}
                                               : Vec3{1.0, 0.0, 0.0};
    const Vec3 t1raw = up - normal * normal.dot(up);
    const float t1len = t1raw.length();
    if (!(t1len > 1.0e-6f)) return specular;
    const Vec3 t1 = t1raw * (1.0f / t1len);
    const Vec3 t2{normal.y * t1.z - normal.z * t1.y,
                  normal.z * t1.x - normal.x * t1.z,
                  normal.x * t1.y - normal.y * t1.x};
    // Cosine-weighted hemisphere sample from the deterministic key.
    const float u = static_cast<float>(key & 0xFFFFu) * (1.0f / 65535.0f);
    const float v = static_cast<float>((key >> 16) & 0xFFFFu) * (1.0f / 65535.0f);
    const float r = std::sqrt(u);
    const float phi = 6.28318530718f * v;
    const Vec3 scatter = t1 * (r * std::cos(phi)) +
                         t2 * (r * std::sin(phi)) +
                         normal * std::sqrt(std::max(0.0f, 1.0f - u));
    Vec3 blended = specular * (1.0f - amount) + scatter * amount;
    const float len = blended.length();
    if (!std::isfinite(len) || !(len > 1.0e-6f)) return specular;
    return blended * (1.0f / len);
}

} // namespace detail

struct SppRoomMeasurement {
    bool valid = false;
    bool roofDetected = false;       // informational (>= 44% measured overhead cover)
    float roofCoverage = 0.0f;       // 0..1 overhead fraction within probe range
    unsigned rays = 0;
    unsigned visibilityRays = 0;
    unsigned hits = 0;
    unsigned visibleReturns = 0;
    float earlyVisibility = 0.0f;    // fraction of < 50 ms arrivals visible to listener
    float lateVisibility = 0.0f;     // fraction of >= 50 ms arrivals visible to listener
    // RT Audio port chamber: mean path length of returns that travel *away* past the
    // first bounce boundary before coming back (> 50 ms, i.e. >= ~17 m of extra path).
    // These are the returns from a connected space rather than from the listener's own
    // walls, and their flight time is what the port chamber's arrival delay is set from.
    float portDistanceMeters = 0.0f;
    float portVisibility = 0.0f;
    // Phase 2 material spectra: fraction of bounce surfaces carrying the
    // material table's `diffuse` flag (gravel/grass/snow/moss/wool...).
    // Rough rooms scatter more energy per bounce and their late field goes
    // darker; 0 when nothing was sampled (fail closed to specular).
    float diffuseFraction = 0.0f;
    float meanVisibleDistance = 0.0f;
    float meanEarlyArrivalMeters = 0.0f; // full listener-to-hit-to-listener path, visible early returns
    float meanLateArrivalMeters = 0.0f;  // same path length for visible late returns
    float decaySeconds = 0.0f;
};

inline SppRoomMeasurement measureSppRoom(
    const IBlockWorld& world, Vec3 listener,
    const RaycastMeasurement& base,
    const DirectionalRoomAnalysis* directional = nullptr,
    unsigned primaryRays = 24) noexcept {
    SppRoomMeasurement out;
    if (!world.queriesAvailable() || !probeIsSane(base.probe)) return out;
    // Bedrock's adapter rejects coordinates beyond this bound. Check before the
    // floating-point-to-integer conversion as well, which would otherwise be unsafe.
    constexpr double coordinateLimit = 3.0e7;
    if (!std::isfinite(listener.x) || !std::isfinite(listener.y) || !std::isfinite(listener.z) ||
        std::abs(listener.x) > coordinateLimit || std::abs(listener.y) > coordinateLimit ||
        std::abs(listener.z) > coordinateLimit) return out;
    const bool directionalUsable = directional != nullptr && directional->valid &&
        std::isfinite(directional->ceilingCoverage) &&
        std::isfinite(directional->effectiveAbsorption) &&
        std::isfinite(directional->effectiveEnclosure);

    const BlockPos listenerBlock{
        static_cast<int>(std::floor(listener.x)),
        static_cast<int>(std::floor(listener.y)),
        static_cast<int>(std::floor(listener.z)),
    };

    if (directionalUsable) {
        out.roofCoverage = std::clamp(directional->ceilingCoverage, 0.0f, 1.0f);
        out.roofDetected = out.roofCoverage >= 0.44f;
    } else {
        out.roofCoverage = std::clamp(1.0f - base.probe.openSky, 0.0f, 1.0f);
        out.roofDetected = out.roofCoverage >= 0.44f;
    }

    double distanceSum = 0.0;
    double earlyArrivalDistanceSum = 0.0;
    double lateArrivalDistanceSum = 0.0;
    unsigned early = 0, earlyVisible = 0;
    unsigned late = 0, lateVisible = 0;
    unsigned upwardHits = 0, lateralHits = 0;
    unsigned upwardSamples = 0, lateralSamples = 0;
    double portDistanceSum = 0.0;
    unsigned portVisible = 0;
    unsigned materialSamples = 0, diffuseSamples = 0;

    // SPP casts from the listener, reflects across hit normals, and tests return
    // visibility back to the listener. Bounded to 64 Fibonacci-sphere primary paths (24 by default;
    // Modern Reverb asks for double its stage primary for a denser trace) x 3 bounces;
    // first leg reaches 96 m so large and jagged caverns register smooth,
    // position-consistent visible returns.
    const unsigned kRayCount = std::clamp(primaryRays, 1u, 64u);
    constexpr unsigned kMaxBounces = 3;
    for (unsigned ray = 0; ray < kRayCount; ++ray) {
        Vec3 origin = listener;
        Vec3 dir = detail::sphereDirection(ray, kRayCount);
        const Vec3 initialDir = dir;
        if (initialDir.y >= 0.35) ++upwardSamples;
        else if (initialDir.y > -0.45) ++lateralSamples;
        double travelled = 0.0;
        for (unsigned bounce = 0; bounce < kMaxBounces; ++bounce) {
            ++out.rays;
            const double legRange = (bounce == 0) ? 96.0 : 48.0;
            const RayHit hit = world.raycast(
                origin, origin + dir * legRange, bounce == 0 ? &listenerBlock : nullptr);
            if (!hit.hit) break;
            const double segment = (hit.point - origin).length();
            const double nlen = hit.normal.length();
            if (!std::isfinite(segment) || segment < 0.05 || !std::isfinite(nlen) || !(nlen > 0.001)) break;
            ++out.hits;
            if (bounce == 0) {
                if (initialDir.y >= 0.35) ++upwardHits;
                else if (initialDir.y > -0.45) ++lateralHits;
            }
            travelled += segment;
            const Vec3 normal = hit.normal * (1.0 / nlen);
            const Vec3 start = hit.point + normal * 0.02;
            const bool visible = !world.raycast(start, listener, &hit.block).hit;
            ++out.visibilityRays;
            // Arrival time in seconds including return leg (50 ms early/late split).
            const double arrivalDistance = travelled + (start - listener).length();
            const double arrival = arrivalDistance / 343.0;
            if (arrival < 0.05) {
                ++early;
                if (visible) {
                    ++earlyVisible;
                    earlyArrivalDistanceSum += arrivalDistance;
                }
            } else {
                ++late;
                if (visible) {
                    ++lateVisible;
                    lateArrivalDistanceSum += arrivalDistance;
                }
            }
            // Ignore bare-ground first-bounce returns when nothing overhead or lateral
            // reflects, so a flat floor alone does not fabricate a cube room.
            const bool groundOnlyBounce =
                (bounce == 0 && initialDir.y <= -0.45 && normal.y > 0.7 && segment < 4.0);
            if (visible && !groundOnlyBounce) {
                ++out.visibleReturns;
                distanceSum += travelled;
            }
            // A return that comes from further than the first bounce boundary, from a
            // direction that is not simply the listener's own nearby wall, is the
            // sound of the connected space beyond the doorway. Travel beyond ~17 m of
            // extra path is > 50 ms of flight and cannot be the listener's own room.
            if (visible && bounce >= 1 && !groundOnlyBounce && travelled >= 17.0) {
                ++portVisible;
                portDistanceSum += travelled;
            }
            // Rough materials scatter instead of mirroring (Phase 1). The
            // table's `diffuse` flag (gravel, grass, snow, moss, wool, soul
            // sand...) drives it; smooth stone keeps the exact specular path,
            // so sealed-box measurements over stone are byte-identical to the
            // pre-feature behaviour. Scattering moves coherent early energy
            // into the late field - the physical meaning of a rough wall.
            const Vec3 specular = dir - normal * (2.0 * dir.dot(normal));
            const MaterialAcoustics material = world.acousticsAt(hit.block);
            ++materialSamples;
            if (material.diffuse) ++diffuseSamples;
            dir = material.diffuse
                ? detail::scatterReflection(
                      specular, normal, detail::scatterKey(ray, bounce), 0.85f)
                : specular;
            origin = start;
        }
    }

    // Phase 2 material spectra: share of bounce surfaces that scatter. Same
    // lookup the scatter decision just consumed - no extra world queries.
    if (materialSamples > 0) {
        out.diffuseFraction = static_cast<float>(diffuseSamples) /
                              static_cast<float>(materialSamples);
    }

    // Normalize by actual directions sampled, rather than the eight upward
    // rays in the 24-ray default. Adaptive quality otherwise makes the same
    // roof appear more open just because fewer primaries were cast.
    const float upwardCoverage = upwardSamples > 0
        ? static_cast<float>(upwardHits) / static_cast<float>(upwardSamples) : 0.0f;
    const float lateralCoverage = lateralSamples > 0
        ? static_cast<float>(lateralHits) / static_cast<float>(lateralSamples) : 0.0f;
    if (!directionalUsable &&
        upwardSamples >= 2 && upwardCoverage >= 0.375f) {
        out.roofCoverage = std::max(out.roofCoverage, upwardCoverage);
        out.roofDetected = out.roofCoverage >= 0.44f;
    }

    out.earlyVisibility = early > 0
        ? static_cast<float>(earlyVisible) / static_cast<float>(early) : 0.0f;
    if (earlyVisible > 0) {
        out.meanEarlyArrivalMeters = static_cast<float>(
            earlyArrivalDistanceSum / static_cast<double>(earlyVisible));
    }
    out.lateVisibility = late > 0
        ? static_cast<float>(lateVisible) / static_cast<float>(late) : 0.0f;
    if (lateVisible > 0) {
        out.meanLateArrivalMeters = static_cast<float>(
            lateArrivalDistanceSum / static_cast<double>(lateVisible));
    }
    // Port returns are scored against every late return, so `portVisibility` reads as
    // "how much of the far-field sound arrives through a connected space" and stays 0
    // in a small sealed room where nothing reflects from beyond 17 m.
    if (portVisible > 0) {
        out.portDistanceMeters = static_cast<float>(
            std::clamp(portDistanceSum / static_cast<double>(portVisible), 0.0, 200.0));
        const unsigned denom = late > 0 ? late : 1u;
        out.portVisibility =
            std::clamp(static_cast<float>(portVisible) / static_cast<float>(denom), 0.0f, 1.0f);
    }

    if (out.visibleReturns == 0 || (upwardHits == 0 && lateralHits == 0)) return out;

    const double side = std::clamp(
        distanceSum / static_cast<double>(out.visibleReturns), 1.0, 180.0);
    out.meanVisibleDistance = static_cast<float>(side);
    // Measured V/S, not an assumed cube.
    //
    // Sabine needs V/S, and `side` is only the mean distance to a visible surface. Turning
    // that into V = side^3, S = 6*side^2 silently assumes the space is a CUBE. For a long
    // tunnel that assumption is wrong and it always errs the same way:
    //
    //   3x3x40 tunnel   true V/S = 0.723   cube of side 5.63 gives 0.938  (+30%)
    //   3x3x80 tunnel   true V/S = 0.736   cube of side 5.69 gives 0.948  (+29%)
    //
    // So a corridor was being voiced as ~30% more reverberant per unit surface than it is,
    // and its length entered only through `side`, which barely moves between 40 and 80
    // blocks. This uses the real spans the directional probe already measured.
    //
    // Deliberately NOT "make decay grow with length": real Sabine says it does not. Doubling
    // a tunnel from 40 to 80 blocks moves V/S by 1.6%, because V and S both grow linearly.
    // Adding length to decay would be less realistic, not more.
    // A cavity of mean wall distance `side` is modelled as a cube. RT Audio (Beta) does NOT
    // rely on this: it measures 4V/S directly by walking diffuse chords
    // (spr/ChordMeanFreePath.hpp), because a cube of the mean wall distance is only correct
    // for a space that is roughly cubic. A pit in a cave floor breaks it badly - the mean
    // wall distance collapses to the pit's own size while the cave overhead is ignored.
    double volume = side * side * side;
    double surface = 6.0 * side * side;

    // Combine base probe material absorption and directional aperture escape when
    // available so large caverns keep their measured decay while open roofs/walls bleed
    // acoustic energy physically instead of toggling on a binary switch.
    double alpha = std::clamp(static_cast<double>(base.probe.meanAbsorption), 0.02, 0.90);
    double coupling = static_cast<double>(base.probe.enclosure * base.probe.enclosure);
    if (directionalUsable) {
        alpha = std::clamp(static_cast<double>(directional->effectiveAbsorption), 0.02, 0.98);
        coupling = std::clamp(static_cast<double>(directional->effectiveEnclosure), 0.0, 1.0);
    } else if (upwardSamples >= 2 && lateralSamples >= 2 &&
               upwardCoverage >= 0.25f && lateralCoverage >= 0.30f) {
        // Scale equivalent 24-ray evidence by coverage, not raw sample counts.
        // Weak evidence from an open roof or sparse walls must not become a cave.
        const double sppEnclosure =
            std::clamp((8.0 * upwardCoverage + 10.0 * lateralCoverage) / 9.0, 0.0, 1.0);
        coupling = std::max(coupling, sppEnclosure * sppEnclosure);
        if (base.probe.meanReflectivity > 0.0f) {
            alpha = std::clamp(static_cast<double>(base.probe.meanAbsorption), 0.02, 0.90);
        }
    }

    const double rawT60 = 0.161 * volume / (surface * alpha) * coupling;
    out.decaySeconds = static_cast<float>(
        std::clamp(rawT60, 0.0, static_cast<double>(kMaxReverbDecaySeconds)));
    out.valid = out.decaySeconds > 0.01f;
    return out;
}

} // namespace sprbedrock::spr
