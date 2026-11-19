#pragma once
// SPP-derived staged room-visibility & enhanced-Sabine adapter.
// Copyright (c) 2025 RedLifeDev (MIT).
// See assets/SPP-LICENSE.txt and docs/SPP-STAGE1.md for attribution and deviations.

#include "spr/DirectionalRoomAnalysis.hpp"
#include "spr/EnvironmentRaycaster.hpp"

#include <algorithm>
#include <cmath>

namespace sprbedrock::spr {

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
    float meanVisibleDistance = 0.0f;
    float decaySeconds = 0.0f;
    // Same Sabine decay computed from the real measured spans (V/S) instead of the assumed
    // cube. Only meaningful when `usedMeasuredGeometry` is true; otherwise it equals
    // `decaySeconds`. This is what RT Audio (Beta) selects, so the default mix is untouched.
    float decaySecondsMeasured = 0.0f;
    bool usedMeasuredGeometry = false;
};

inline SppRoomMeasurement measureSppRoom(
    const IBlockWorld& world, Vec3 listener,
    const RaycastMeasurement& base,
    const DirectionalRoomAnalysis* directional = nullptr) noexcept {
    SppRoomMeasurement out;
    if (!probeIsSane(base.probe)) return out;
    if (!std::isfinite(listener.x) || !std::isfinite(listener.y) || !std::isfinite(listener.z))
        return out;

    const BlockPos listenerBlock{
        static_cast<int>(std::floor(listener.x)),
        static_cast<int>(std::floor(listener.y)),
        static_cast<int>(std::floor(listener.z)),
    };

    if (directional != nullptr && directional->valid) {
        out.roofCoverage = directional->ceilingCoverage;
        out.roofDetected = directional->ceilingCoverage >= 0.44f;
    } else {
        out.roofCoverage = std::clamp(1.0f - base.probe.openSky, 0.0f, 1.0f);
        out.roofDetected = out.roofCoverage >= 0.44f;
    }

    double distanceSum = 0.0;
    unsigned early = 0, earlyVisible = 0;
    unsigned late = 0, lateVisible = 0;
    unsigned upwardHits = 0, lateralHits = 0;
    double portDistanceSum = 0.0;
    unsigned portVisible = 0;

    // SPP casts from the listener, reflects across hit normals, and tests return
    // visibility back to the listener. Bounded to 24 Fibonacci-sphere primary paths
    // x 3 bounces; first leg reaches 96 m so large and jagged caverns register smooth,
    // position-consistent visible returns.
    constexpr unsigned kRayCount = 24;
    constexpr unsigned kMaxBounces = 3;
    for (unsigned ray = 0; ray < kRayCount; ++ray) {
        Vec3 origin = listener;
        Vec3 dir = detail::sphereDirection(ray, kRayCount);
        const Vec3 initialDir = dir;
        double travelled = 0.0;
        for (unsigned bounce = 0; bounce < kMaxBounces; ++bounce) {
            ++out.rays;
            const double legRange = (bounce == 0) ? 96.0 : 48.0;
            const RayHit hit = world.raycast(
                origin, origin + dir * legRange, bounce == 0 ? &listenerBlock : nullptr);
            if (!hit.hit) break;
            const double segment = (hit.point - origin).length();
            const double nlen = hit.normal.length();
            if (!std::isfinite(segment) || segment < 0.05 || !(nlen > 0.001)) break;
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
            const double arrival = (travelled + (start - listener).length()) / 343.0;
            if (arrival < 0.05) {
                ++early;
                if (visible) ++earlyVisible;
            } else {
                ++late;
                if (visible) ++lateVisible;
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
            dir = dir - normal * (2.0 * dir.dot(normal));
            origin = start;
        }
    }

    if (directional == nullptr && upwardHits >= 3) {
        out.roofCoverage = std::max(out.roofCoverage,
                                    std::clamp(static_cast<float>(upwardHits) / 8.0f, 0.0f, 1.0f));
        out.roofDetected = out.roofCoverage >= 0.44f;
    }

    out.earlyVisibility = early > 0
        ? static_cast<float>(earlyVisible) / static_cast<float>(early) : 0.0f;
    out.lateVisibility = late > 0
        ? static_cast<float>(lateVisible) / static_cast<float>(late) : 0.0f;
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
    double volume = side * side * side;
    double surface = 6.0 * side * side;
    if (directional != nullptr && directional->valid) {
        const double length = std::clamp(static_cast<double>(directional->corridorLength), 1.0,
                                         180.0);
        const double width = std::clamp(static_cast<double>(directional->minLateralSpan), 1.0, 180.0);
        // Only trust a vertical span when the space is actually roofed; an open sky column
        // has no usable height and would fabricate a huge surface.
        const double roofedHeight = static_cast<double>(directional->verticalSpan);
        const double height = (directional->ceilingCoverage >= 0.44f && roofedHeight >= 1.0)
            ? std::clamp(roofedHeight, 1.0, 180.0)
            : width;
        const double v = length * width * height;
        const double s = 2.0 * (length * width + width * height + height * length);
        if (std::isfinite(v) && std::isfinite(s) && v > 0.0 && s > 0.0) {
            volume = v;
            surface = s;
            out.usedMeasuredGeometry = true;
        }
    }

    // Combine base probe material absorption and directional aperture escape when
    // available so large caverns keep their measured decay while open roofs/walls bleed
    // acoustic energy physically instead of toggling on a binary switch.
    double alpha = std::clamp(static_cast<double>(base.probe.meanAbsorption), 0.02, 0.90);
    double coupling = static_cast<double>(base.probe.enclosure * base.probe.enclosure);
    if (directional != nullptr && directional->valid) {
        alpha = std::clamp(static_cast<double>(directional->effectiveAbsorption), 0.02, 0.98);
        coupling = std::clamp(static_cast<double>(directional->effectiveEnclosure), 0.0, 1.0);
    } else if (upwardHits >= 2 && lateralHits >= 3) {
        // Large cavern beyond base 48 m probe: measured 96 m SPP returns confirm walls + roof.
        const double sppEnclosure =
            std::clamp(static_cast<double>(upwardHits + lateralHits) / 9.0, 0.0, 1.0);
        coupling = std::max(coupling, sppEnclosure * sppEnclosure);
        if (base.probe.meanReflectivity > 0.0f) {
            alpha = std::clamp(static_cast<double>(base.probe.meanAbsorption), 0.02, 0.90);
        }
    }

    // Recompute so the cube-assumed value and the measured-geometry value can both be
    // reported. `surface`/`volume` above are whichever the geometry path selected, so the
    // cube version has to be rebuilt explicitly for the comparison.
    const double rawT60 = 0.161 * volume / (surface * alpha) * coupling;
    const double cubeVolume = side * side * side;
    const double cubeSurface = 6.0 * side * side;
    const double rawT60Cube = 0.161 * cubeVolume / (cubeSurface * alpha) * coupling;
    const auto clampDecay = [](double v) {
        return static_cast<float>(std::clamp(v, 0.0, static_cast<double>(kMaxReverbDecaySeconds)));
    };

    // Default stays the cube figure so nothing about the current mix changes. RT Audio
    // (Beta) selects `decaySecondsMeasured` when it is available.
    out.decaySeconds = clampDecay(out.usedMeasuredGeometry ? rawT60Cube : rawT60);
    out.decaySecondsMeasured = out.usedMeasuredGeometry ? clampDecay(rawT60) : out.decaySeconds;
    out.valid = out.decaySeconds > 0.01f;
    return out;
}

} // namespace sprbedrock::spr
