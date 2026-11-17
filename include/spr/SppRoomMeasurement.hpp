#pragma once
// SPP-derived staged adapter. Copyright (c) 2025 RedLifeDev (MIT).
// See assets/SPP-LICENSE.txt and docs/SPP-STAGE1.md for attribution and deviations.
#include "spr/EnvironmentRaycaster.hpp"
namespace sprbedrock::spr {
struct SppRoomMeasurement {
    bool valid = false;
    bool roofDetected = false;
    unsigned rays = 0, hits = 0, visibleReturns = 0;
    float earlyVisibility = 0, lateVisibility = 0, decaySeconds = 0;
};
inline SppRoomMeasurement measureSppRoom(const IBlockWorld& world, Vec3 listener,
                                        const RaycastMeasurement& base) noexcept {
    SppRoomMeasurement out;
    if (!probeIsSane(base.probe)) return out;
    // Five longer roof probes: a hit vetoes 'open sky'. A miss remains a
    // finite-range heuristic, not proof of native skylight visibility.
    const Vec3 roofDirections[] = {{0,1,0},{.2,1,0},{-.2,1,0},{0,1,.2},{0,1,-.2}};
    const BlockPos listenerBlock{static_cast<int>(std::floor(listener.x)),
        static_cast<int>(std::floor(listener.y)), static_cast<int>(std::floor(listener.z))};
    for (auto dir : roofDirections)
        if (world.raycast(listener, listener + dir * 256.0, &listenerBlock).hit)
            out.roofDetected = true;
    double distanceSum = 0;
    unsigned early = 0, earlyVisible = 0, late = 0, lateVisible = 0;
    // SPP casts from the listener, reflects directions, then tests visibility
    // back to the listener. Keep CPU bounded: 12 paths, at most 3 hits each.
    for (unsigned ray = 0; ray < 12; ++ray) {
        Vec3 origin = listener, dir = detail::sphereDirection(ray, 12);
        double travelled = 0;
        for (unsigned bounce = 0; bounce < 3; ++bounce) {
            ++out.rays;
            const auto hit = world.raycast(origin, origin + dir * 48.0,
                                           bounce == 0 ? &listenerBlock : nullptr);
            if (!hit.hit) break;
            const double segment = (hit.point - origin).length();
            const double nlen = hit.normal.length();
            if (!std::isfinite(segment) || segment < .001 || !(nlen > .001)) break;
            ++out.hits;
            travelled += segment;
            const auto normal = hit.normal * (1.0 / nlen);
            const auto start = hit.point + normal * .02;
            const bool visible = !world.raycast(start, listener, &hit.block).hit;
            // Use seconds consistently (Java helper mixes a ticks-named speed
            // with a 50ms comment). Include the return leg in the arrival time.
            const double arrival = (travelled + (start - listener).length()) / 343.0;
            if (arrival < .05) { ++early; if (visible) ++earlyVisible; }
            else { ++late; if (visible) ++lateVisible; }
            if (visible) { ++out.visibleReturns; distanceSum += travelled; }
            dir = dir - normal * (2.0 * dir.dot(normal));
            origin = start;
        }
    }
    out.earlyVisibility = early ? float(earlyVisible) / early : 0;
    out.lateVisibility = late ? float(lateVisible) / late : 0;
    if (!out.visibleReturns) return out;
    // SPP enhanced model uses mean visible-path distance cubed for volume.
    // Surface identity is unavailable in this adapter: use a cube-equivalent
    // surface estimate and the existing measured absorption, not invented IDs.
    const double side = std::clamp(distanceSum / out.visibleReturns, .5, 200.0);
    const double volume = side * side * side;
    const double surface = 6.0 * side * side;
    const double alpha = std::clamp(double(base.probe.meanAbsorption), .01, .9);
    out.decaySeconds = float(std::clamp(.161 * volume / (surface * alpha) *
        base.probe.enclosure * base.probe.enclosure, 0.0, 8.0));
    out.valid = true;
    return out;
}
}
