#pragma once

// Additive directional room analysis for SPRZ: measures horizontal wall sectors,
// corridor length/width, upper-horizon rim enclosure, overhead ceiling height and
// coverage, and downward floor distance separately alongside the original spherical
// SPR probe and SPP multi-bounce visibility model.
//
// Design invariants:
//   * Deterministic, zero-allocation, noexcept, bounded cost (30 single-leg rays).
//   * A finite-range ray miss is recorded explicitly as "unresolved beyond range",
//     never claimed as proven native skylight or infinite empty space.
//   * No binary roof=cave or no-roof=silent rule: open apertures act physically as
//     unit-absorption (alpha = 1.0) escape surfaces in Sabine decay while opposing
//     reflective cliffs or walls can still authorize measured outdoor echo and
//     bounded early reflections.

#include "spr/EnvironmentRaycaster.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace sprbedrock::spr {

enum class AcousticSpaceKind : std::uint8_t {
    Invalid = 0,
    OpenVoid = 1,
    OpenField = 2,
    Cliff = 3,
    Shelter = 4,
    Canyon = 5,
    Tunnel = 6,
    EnclosedRoom = 7,
    LargeCavern = 8,
};

inline const char* spaceKindName(AcousticSpaceKind kind) noexcept {
    switch (kind) {
        case AcousticSpaceKind::Invalid: return "invalid";
        case AcousticSpaceKind::OpenVoid: return "open_void";
        case AcousticSpaceKind::OpenField: return "open_field";
        case AcousticSpaceKind::Cliff: return "cliff";
        case AcousticSpaceKind::Shelter: return "shelter";
        case AcousticSpaceKind::Canyon: return "canyon";
        case AcousticSpaceKind::Tunnel: return "tunnel";
        case AcousticSpaceKind::EnclosedRoom: return "enclosed_room";
        case AcousticSpaceKind::LargeCavern: return "large_cavern";
    }
    return "invalid";
}

struct DirectionalRoomSettings {
    float horizontalRange = 96.0f;  // 8 azimuthal sectors at level elevation
    float horizonRange = 96.0f;     // 8 interleaved sectors at +24 deg elevation
    float ceilingRange = 128.0f;    // 9 upward dome rays (zenith + 18 deg + 38 deg)
    float floorRange = 64.0f;       // 5 downward rays (nadir + 28 deg ring)
    // Ignore listenerBlock handles self-hit; 0.15 m captures 2-block-tall mine
    // ceilings (0.38 m above Bedrock's 1.62 m eye height) and 1-wide shafts (0.5 m).
    float minHitDistance = 0.15f;
};

struct DirectionalRoomAnalysis {
    static constexpr std::size_t kHorizontalRays = 8;
    static constexpr std::size_t kHorizonRays = 8;
    static constexpr std::size_t kCeilingRays = 9;
    static constexpr std::size_t kFloorRays = 5;
    static constexpr std::size_t kTotalRays =
        kHorizontalRays + kHorizonRays + kCeilingRays + kFloorRays;

    bool valid = false;
    std::uint32_t raysCast = 0;
    std::uint32_t totalHits = 0;

    // Horizontal (level wall ring, 8 sectors = 4 opposing axes)
    std::array<float, kHorizontalRays> wallDistances{};
    std::array<bool, kHorizontalRays> wallHitMask{};
    std::array<float, kHorizontalRays> wallReflectivity{};
    std::uint8_t wallHits = 0;
    std::uint8_t wallUnresolved = 0;        // missed within horizontalRange
    std::uint8_t opposingWallPairs = 0;     // 0..4 axes with hits on both sides
    std::uint8_t openCorridorAxes = 0;      // 0..4 axes with >= 1 long/unresolved end
    float wallCoverage = 0.0f;              // 0..1
    float nearWallCoverage = 0.0f;          // fraction within 24 m
    float minWallDistance = 0.0f;
    float maxWallDistance = 0.0f;
    float meanWallDistance = 0.0f;
    float minLateralSpan = 0.0f;            // narrowest opposing-wall separation
    float meanLateralSpan = 0.0f;           // average opposing-wall separation
    float corridorLength = 0.0f;            // longest horizontal axis span (bounded)
    float corridorAspect = 1.0f;            // corridorLength / minLateralSpan

    // Upper-horizon (+24 deg interleaved ring, detects cliff rims, domes, doorways)
    std::uint8_t horizonHits = 0;
    std::uint8_t horizonUnresolved = 0;
    std::uint8_t opposingHorizonPairs = 0;
    float horizonCoverage = 0.0f;           // 0..1
    float meanHorizonDistance = 0.0f;

    // Vertical upward (overhead ceiling dome)
    std::uint8_t ceilingHits = 0;
    std::uint8_t ceilingUnresolved = 0;     // unknown beyond ceilingRange, NOT proven sky
    bool zenithHit = false;
    float ceilingCoverage = 0.0f;           // 0..1
    float zenithDistance = 0.0f;
    float minCeilingHeight = 0.0f;
    float meanCeilingHeight = 0.0f;
    float maxCeilingHeight = 0.0f;

    // Vertical downward (floor & drop-off)
    std::uint8_t floorHits = 0;
    std::uint8_t floorUnresolved = 0;
    bool nadirHit = false;
    float floorCoverage = 0.0f;             // 0..1
    float floorDistance = 0.0f;             // direct nadir clearance (or nearest floor hit)
    float meanFloorDistance = 0.0f;
    float maxFloorDrop = 0.0f;
    float verticalSpan = 0.0f;              // measured floor-to-ceiling height when roofed

    // Material & physical acoustic synthesis
    float lateralEnclosure = 0.0f;          // blended horizontal + upper-horizon coverage
    float effectiveEnclosure = 0.0f;        // coupled 3D enclosure (excludes lone ground)
    float openApertureFraction = 1.0f;      // fraction of acoustic boundary escaping freely
    float meanReflectivity = 0.0f;
    float meanAbsorption = 0.25f;
    float effectiveAbsorption = 1.0f;       // material absorption + aperture escape loss
    float characteristicSize = 0.0f;        // metres, for EFX modal density
    float sabineDecaySeconds = 0.0f;        // aperture-weighted Sabine T60 (0..20 s)

    // Continuous environment authorities in [0, 1] (no binary cliff)
    float reverbAuthority = 0.0f;
    float echoAuthority = 0.0f;
    float echoDistance = 0.0f;              // primary reflective distance driving echo delay
    float echoSpreadDistance = 0.0f;        // secondary reflective distance for LR delay
    float echoFeedbackTarget = 0.0f;        // physical repeat strength (single cliff < canyon < cavern)

    // Safe virtual-source offset direction guaranteed clear of immediate solid walls
    Vec3 clearProbeOffset{0.0, 0.0, 0.0};
    bool listenerUnderwater = false;
    AcousticSpaceKind spaceKind = AcousticSpaceKind::Invalid;
};

namespace detail {

inline float smoothstep01(float edge0, float edge1, float x) noexcept {
    if (!(edge1 > edge0) || !std::isfinite(x)) return x >= edge1 ? 1.0f : 0.0f;
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

inline Vec3 azimuthElevationDir(double azimuthRad, double elevationRad) noexcept {
    const double ce = std::cos(elevationRad);
    return Vec3{ce * std::cos(azimuthRad), std::sin(elevationRad), ce * std::sin(azimuthRad)};
}

} // namespace detail

inline DirectionalRoomAnalysis measureDirectionalRoom(
    const IBlockWorld& world, Vec3 listener,
    const DirectionalRoomSettings& settings = {}) noexcept {
    DirectionalRoomAnalysis out;
    if (!std::isfinite(listener.x) || !std::isfinite(listener.y) || !std::isfinite(listener.z))
        return out;

    constexpr double kPi = 3.14159265358979323846;
    const float hRange = std::clamp(settings.horizontalRange, 8.0f, 256.0f);
    const float uRange = std::clamp(settings.horizonRange, 8.0f, 256.0f);
    const float cRange = std::clamp(settings.ceilingRange, 8.0f, 256.0f);
    const float fRange = std::clamp(settings.floorRange, 4.0f, 256.0f);
    const float minHit = std::clamp(settings.minHitDistance, 0.05f, 2.0f);

    const BlockPos listenerBlock{
        static_cast<std::int32_t>(std::floor(listener.x)),
        static_cast<std::int32_t>(std::floor(listener.y)),
        static_cast<std::int32_t>(std::floor(listener.z)),
    };
    out.listenerUnderwater = world.water(listenerBlock);

    double weightedReflectivity = 0.0;
    double reflectivityWeight = 0.0;

    const auto sampleSurface = [&](const RayHit& hit, double weight) noexcept -> float {
        const bool sturdy = world.sturdyFace(hit.block, hit.normal);
        const float raw = sturdy ? world.reflectivity(hit.block) : 0.10f;
        const float refl = std::isfinite(raw) ? std::clamp(raw, 0.02f, 4.0f) : 0.5f;
        weightedReflectivity += static_cast<double>(refl) * weight;
        reflectivityWeight += weight;
        return refl;
    };

    // 1. Horizontal wall ring: 8 level sectors (45 deg steps).
    double wallDistSum = 0.0;
    std::uint8_t nearWalls = 0;
    float minWall = hRange;
    float maxWall = 0.0f;
    std::size_t clearestSector = 0;
    float clearestDist = 0.0f;

    for (std::size_t i = 0; i < DirectionalRoomAnalysis::kHorizontalRays; ++i) {
        const double az = (2.0 * kPi * static_cast<double>(i)) /
                          static_cast<double>(DirectionalRoomAnalysis::kHorizontalRays);
        const Vec3 dir{std::cos(az), 0.0, std::sin(az)};
        const RayHit hit =
            world.raycast(listener, listener + dir * static_cast<double>(hRange), &listenerBlock);
        ++out.raysCast;
        if (hit.hit) {
            const double d = (hit.point - listener).length();
            if (std::isfinite(d) && d >= static_cast<double>(minHit)) {
                const float df = std::min(static_cast<float>(d), hRange);
                out.wallHitMask[i] = true;
                out.wallDistances[i] = df;
                out.wallReflectivity[i] = sampleSurface(hit, 1.25);
                ++out.wallHits;
                ++out.totalHits;
                if (df <= 24.0f) ++nearWalls;
                wallDistSum += static_cast<double>(df);
                minWall = std::min(minWall, df);
                maxWall = std::max(maxWall, df);
                if (df > clearestDist) {
                    clearestDist = df;
                    clearestSector = i;
                }
                continue;
            }
        }
        out.wallHitMask[i] = false;
        out.wallDistances[i] = hRange;
        out.wallReflectivity[i] = 0.0f;
        ++out.wallUnresolved;
        if (hRange > clearestDist) {
            clearestDist = hRange;
            clearestSector = i;
        }
    }

    out.wallCoverage = static_cast<float>(out.wallHits) /
                       static_cast<float>(DirectionalRoomAnalysis::kHorizontalRays);
    out.nearWallCoverage = static_cast<float>(nearWalls) /
                           static_cast<float>(DirectionalRoomAnalysis::kHorizontalRays);
    if (out.wallHits > 0) {
        out.minWallDistance = minWall;
        out.maxWallDistance = maxWall;
        out.meanWallDistance =
            static_cast<float>(wallDistSum / static_cast<double>(out.wallHits));
    }

    if (clearestDist > 0.35f) {
        const double az = (2.0 * kPi * static_cast<double>(clearestSector)) /
                          static_cast<double>(DirectionalRoomAnalysis::kHorizontalRays);
        const double step = std::min(0.75, static_cast<double>(clearestDist) * 0.45);
        out.clearProbeOffset = Vec3{std::cos(az) * step, 0.0, std::sin(az) * step};
    }

    // Opposing wall pairs and corridor aspect across the 4 horizontal axes.
    float minPair = 2.0f * hRange;
    float pairSum = 0.0f;
    float maxAxis = 0.0f;
    for (std::size_t axis = 0; axis < 4; ++axis) {
        const std::size_t opp = axis + 4;
        const float dA = out.wallDistances[axis];
        const float dB = out.wallDistances[opp];
        const bool hitA = out.wallHitMask[axis];
        const bool hitB = out.wallHitMask[opp];
        const float axisSpan = dA + dB;
        maxAxis = std::max(maxAxis, axisSpan);
        if (hitA && hitB) {
            ++out.opposingWallPairs;
            minPair = std::min(minPair, axisSpan);
            pairSum += axisSpan;
        }
        if ((!hitA || dA >= 24.0f) && (!hitB || dB >= 24.0f)) {
            ++out.openCorridorAxes;
        } else if ((!hitA || !hitB) && axisSpan >= 36.0f) {
            ++out.openCorridorAxes;
        }
    }
    out.corridorLength = maxAxis;
    if (out.opposingWallPairs > 0) {
        out.minLateralSpan = minPair;
        out.meanLateralSpan = pairSum / static_cast<float>(out.opposingWallPairs);
        out.corridorAspect =
            out.corridorLength / std::max(out.minLateralSpan, 1.0f);
    }

    // 2. Upper-horizon ring: 8 interleaved sectors at +24 deg elevation.
    constexpr double kHorizonElev = 24.0 * (kPi / 180.0);
    std::array<bool, DirectionalRoomAnalysis::kHorizonRays> horizonMask{};
    std::array<float, DirectionalRoomAnalysis::kHorizonRays> horizonDist{};
    std::array<float, DirectionalRoomAnalysis::kHorizonRays> horizonRefl{};
    double horizonDistSum = 0.0;

    for (std::size_t i = 0; i < DirectionalRoomAnalysis::kHorizonRays; ++i) {
        const double az = (2.0 * kPi * (static_cast<double>(i) + 0.5)) /
                          static_cast<double>(DirectionalRoomAnalysis::kHorizonRays);
        const Vec3 dir = detail::azimuthElevationDir(az, kHorizonElev);
        const RayHit hit =
            world.raycast(listener, listener + dir * static_cast<double>(uRange), &listenerBlock);
        ++out.raysCast;
        if (hit.hit) {
            const double d = (hit.point - listener).length();
            if (std::isfinite(d) && d >= static_cast<double>(minHit)) {
                // Distinguish a vertical upper wall / cliff face from the flat underside
                // of a low open-sided porch roof (normal.y < -0.5 with no wall below).
                const bool verticalFace = std::abs(hit.normal.y) < 0.5;
                const std::size_t nearSecA = i;
                const std::size_t nearSecB =
                    (i + 1) % DirectionalRoomAnalysis::kHorizontalRays;
                const bool backedByWall =
                    out.wallHitMask[nearSecA] || out.wallHitMask[nearSecB];
                if (verticalFace || backedByWall) {
                    const float df = std::min(static_cast<float>(d), uRange);
                    horizonMask[i] = true;
                    horizonDist[i] = df;
                    horizonRefl[i] = sampleSurface(hit, 1.15);
                    ++out.horizonHits;
                    ++out.totalHits;
                    horizonDistSum += static_cast<double>(df);
                    continue;
                }
            }
        }
        horizonDist[i] = uRange;
        ++out.horizonUnresolved;
    }
    out.horizonCoverage = static_cast<float>(out.horizonHits) /
                          static_cast<float>(DirectionalRoomAnalysis::kHorizonRays);
    if (out.horizonHits > 0) {
        out.meanHorizonDistance =
            static_cast<float>(horizonDistSum / static_cast<double>(out.horizonHits));
    }
    for (std::size_t axis = 0; axis < 4; ++axis) {
        if (horizonMask[axis] && horizonMask[axis + 4]) ++out.opposingHorizonPairs;
    }

    // 3. Vertical upward dome: zenith + 4 rays at 24 deg tilt + 4 rays at 42 deg tilt.
    // Distinguishes real overhead ceilings / inward-curving cave domes from vertical
    // open-top canyon cliffs (where normal.y == 0 at the same lateral radius as the wall).
    constexpr double kInnerElev = 66.0 * (kPi / 180.0);  // 24 deg from zenith
    constexpr double kOuterElev = 48.0 * (kPi / 180.0);  // 42 deg from zenith
    std::array<Vec3, DirectionalRoomAnalysis::kCeilingRays> ceilDirs{};
    std::array<std::size_t, DirectionalRoomAnalysis::kCeilingRays> ceilWallSec{};
    ceilDirs[0] = Vec3{0.0, 1.0, 0.0};
    ceilWallSec[0] = 0;
    for (std::size_t k = 0; k < 4; ++k) {
        const double azInner = (0.5 * kPi) * static_cast<double>(k);
        const double azOuter = azInner + (0.25 * kPi);
        ceilDirs[1 + k] = detail::azimuthElevationDir(azInner, kInnerElev);
        ceilWallSec[1 + k] = k * 2;      // sectors 0, 2, 4, 6
        ceilDirs[5 + k] = detail::azimuthElevationDir(azOuter, kOuterElev);
        ceilWallSec[5 + k] = k * 2 + 1;  // sectors 1, 3, 5, 7
    }

    double ceilHeightSum = 0.0;
    float minCeil = cRange;
    float maxCeil = 0.0f;
    for (std::size_t i = 0; i < DirectionalRoomAnalysis::kCeilingRays; ++i) {
        const Vec3 dir = ceilDirs[i];
        const RayHit hit =
            world.raycast(listener, listener + dir * static_cast<double>(cRange), &listenerBlock);
        ++out.raysCast;
        if (hit.hit) {
            const double d = (hit.point - listener).length();
            if (std::isfinite(d) && d >= static_cast<double>(minHit)) {
                const double dx = hit.point.x - listener.x;
                const double dz = hit.point.z - listener.z;
                const float horizR = static_cast<float>(std::sqrt(dx * dx + dz * dz));
                const std::size_t ws = ceilWallSec[i];
                const bool downwardFace = hit.normal.y < -0.35;
                // A side-face hit counts as ceiling only if it steps inward over the
                // listener relative to the vertical wall at that azimuth (cave arch/dome),
                // not if it merely grazes a sheer vertical open-top canyon wall.
                const bool overhangingStep =
                    (i > 0) && (!out.wallHitMask[ws] || horizR + 0.6f < out.wallDistances[ws]);
                // In a tall sealed chamber/shaft (zenith confirmed a real roof and walls
                // surround the listener), steep cone rays hitting the upper shaft walls
                // confirm the upper volume stays closed rather than escaping to sky.
                const bool enclosedUpperShaft =
                    (i > 0 && i <= 4) && out.zenithHit && out.wallCoverage >= 0.75f &&
                    (hit.point.y - listener.y) >= 0.50 * static_cast<double>(out.zenithDistance);
                if (i == 0 || downwardFace || overhangingStep || enclosedUpperShaft) {
                    const float height = std::clamp(
                        enclosedUpperShaft
                            ? out.zenithDistance
                            : static_cast<float>(std::max(hit.point.y - listener.y, d * dir.y)),
                        minHit, cRange);
                    sampleSurface(hit, 1.25);
                    ++out.ceilingHits;
                    ++out.totalHits;
                    if (i == 0) {
                        out.zenithHit = true;
                        out.zenithDistance = height;
                    }
                    ceilHeightSum += static_cast<double>(height);
                    minCeil = std::min(minCeil, height);
                    maxCeil = std::max(maxCeil, height);
                    continue;
                }
            }
        }
        ++out.ceilingUnresolved;
    }
    out.ceilingCoverage = static_cast<float>(out.ceilingHits) /
                          static_cast<float>(DirectionalRoomAnalysis::kCeilingRays);
    if (out.ceilingHits > 0) {
        out.minCeilingHeight = minCeil;
        out.maxCeilingHeight = maxCeil;
        out.meanCeilingHeight =
            static_cast<float>(ceilHeightSum / static_cast<double>(out.ceilingHits));
    }

    // 4. Vertical downward cone: nadir + 4 rays at 28 deg from nadir.
    // Floor gets lower reflectivity weight so plain grass/stone ground alone never
    // dominates room material estimates when overhead and walls are absent.
    constexpr double kFloorElev = -62.0 * (kPi / 180.0);
    std::array<Vec3, DirectionalRoomAnalysis::kFloorRays> floorDirs{};
    floorDirs[0] = Vec3{0.0, -1.0, 0.0};
    for (std::size_t k = 0; k < 4; ++k) {
        floorDirs[1 + k] = detail::azimuthElevationDir((0.5 * kPi) * static_cast<double>(k),
                                                       kFloorElev);
    }

    double floorDropSum = 0.0;
    float minFloor = fRange;
    float maxFloor = 0.0f;
    for (std::size_t i = 0; i < DirectionalRoomAnalysis::kFloorRays; ++i) {
        const Vec3 dir = floorDirs[i];
        const RayHit hit =
            world.raycast(listener, listener + dir * static_cast<double>(fRange), &listenerBlock);
        ++out.raysCast;
        if (hit.hit) {
            const double d = (hit.point - listener).length();
            if (std::isfinite(d) && d >= static_cast<double>(minHit)) {
                const float drop = std::clamp(
                    static_cast<float>(std::max(listener.y - hit.point.y, d * (-dir.y))),
                    minHit, fRange);
                sampleSurface(hit, 0.45);
                ++out.floorHits;
                ++out.totalHits;
                if (i == 0) {
                    out.nadirHit = true;
                    out.floorDistance = drop;
                }
                floorDropSum += static_cast<double>(drop);
                minFloor = std::min(minFloor, drop);
                maxFloor = std::max(maxFloor, drop);
                continue;
            }
        }
        ++out.floorUnresolved;
    }
    out.floorCoverage = static_cast<float>(out.floorHits) /
                        static_cast<float>(DirectionalRoomAnalysis::kFloorRays);
    if (out.floorHits > 0) {
        if (!out.nadirHit) out.floorDistance = minFloor;
        out.meanFloorDistance =
            static_cast<float>(floorDropSum / static_cast<double>(out.floorHits));
        out.maxFloorDrop = maxFloor;
    }
    if (out.ceilingHits > 0 && out.floorHits > 0) {
        out.verticalSpan = out.meanCeilingHeight + out.meanFloorDistance;
    } else if (out.ceilingHits > 0) {
        out.verticalSpan = out.meanCeilingHeight;
    }

    // Material absorption from actually hit reflective surfaces.
    if (reflectivityWeight > 0.0) {
        out.meanReflectivity =
            static_cast<float>(weightedReflectivity / reflectivityWeight);
        out.meanAbsorption = detail::absorptionFromReflectivity(out.meanReflectivity);
    } else {
        out.meanReflectivity = 0.0f;
        out.meanAbsorption = 0.90f;
    }
    const float surfaceHardness =
        std::clamp(1.0f - out.meanAbsorption, 0.08f, 0.98f);

    // Separate lateral vs vertical coupling.
    // A bare ground plane has floorCoverage = 1.0, lateralEnclosure = 0, ceilingCoverage = 0,
    // which yields zero trapped bounces and zero reverb/echo.
    out.lateralEnclosure =
        std::clamp(0.60f * out.wallCoverage + 0.40f * out.horizonCoverage, 0.0f, 1.0f);
    const float verticalCouple =
        (out.ceilingCoverage > 0.0f && out.floorCoverage > 0.0f)
            ? std::min(out.ceilingCoverage, std::max(out.floorCoverage, 0.5f))
            : 0.45f * out.ceilingCoverage;
    const float pairRatio = static_cast<float>(out.opposingWallPairs) / 4.0f;
    const float horizonPairRatio = static_cast<float>(out.opposingHorizonPairs) / 4.0f;

    // Boundary solid fraction across all 6 faces of a reference enclosure:
    //   4 lateral walls (weight 0.56), 1 roof (weight 0.30), 1 floor (weight 0.14).
    // Floor contributes only in proportion to overhead/lateral opposition so flat
    // open ground cannot trap acoustic energy by itself.
    const float floorOpposition =
        std::clamp(std::max(out.ceilingCoverage, out.lateralEnclosure), 0.0f, 1.0f);
    const float solidBoundaryFraction = std::clamp(
        0.56f * out.lateralEnclosure +
        0.30f * out.ceilingCoverage +
        0.14f * (out.floorCoverage * floorOpposition),
        0.0f, 1.0f);
    out.openApertureFraction = std::clamp(1.0f - solidBoundaryFraction, 0.0f, 1.0f);
    out.effectiveEnclosure = solidBoundaryFraction;

    // Aperture-aware absorption: solid faces absorb at meanAbsorption, open faces
    // escape to free field at alpha = 1.0.
    out.effectiveAbsorption = std::clamp(
        solidBoundaryFraction * out.meanAbsorption + out.openApertureFraction * 1.0f,
        0.02f, 1.0f);

    // Classify dominant geometric archetype and derive continuous authorities.
    const bool isNarrowCorridor =
        out.opposingWallPairs >= 1 &&
        out.minLateralSpan > 0.0f && out.minLateralSpan <= 11.0f &&
        out.corridorAspect >= 3.2f &&
        out.openCorridorAxes >= 1;

    const bool isRoofedTunnel =
        isNarrowCorridor &&
        out.ceilingCoverage >= 0.44f &&
        out.meanCeilingHeight > 0.0f && out.meanCeilingHeight <= 12.0f;

    // Wide low/medium overhead cover with open sides (porch, gazebo, overhang, pavilion).
    // A single floating block or lone branch hits 1..2 of 9 ceiling rays (<= 0.22) and
    // stays strictly below shelter coupling.
    const float shelterProximity = out.ceilingHits > 0
        ? (1.0f - detail::smoothstep01(5.0f, 22.0f, out.meanCeilingHeight))
        : 0.0f;
    const float shelterStrength =
        detail::smoothstep01(0.38f, 0.85f, verticalCouple) *
        shelterProximity *
        (0.55f + 0.45f * surfaceHardness);

    // Canyon / ravine / courtyard / tall-walled chasm: opposing lateral walls with
    // substantial vertical rim presence (+24 deg horizon hits), even when ceiling rays
    // escape or remain unresolved beyond 128 m.
    const float canyonOpposition =
        std::max(detail::smoothstep01(0.20f, 0.75f, pairRatio),
                 detail::smoothstep01(0.20f, 0.75f, horizonPairRatio));
    const float canyonRim =
        detail::smoothstep01(0.18f, 0.70f, out.horizonCoverage);
    const float canyonWalls =
        detail::smoothstep01(0.30f, 0.85f, out.wallCoverage);
    const float canyonStrength = canyonOpposition * (0.45f * canyonWalls + 0.55f * canyonRim);

    // Full 3D cavity coupling (rooms, houses, caves, and massive underground caverns).
    const float cavityStrength =
        detail::smoothstep01(0.32f, 0.88f, out.lateralEnclosure) *
        detail::smoothstep01(0.28f, 0.85f, out.ceilingCoverage);

    // Tunnel coupling: tight lateral walls + overhead ceiling sustain strong axial/cross
    // reflections even though the two ends along the tunnel axis are open.
    const float tunnelStrength = isRoofedTunnel
        ? detail::smoothstep01(0.24f, 0.65f, pairRatio) *
          detail::smoothstep01(0.40f, 0.85f, out.ceilingCoverage) *
          (1.0f - detail::smoothstep01(7.0f, 14.0f, out.minLateralSpan))
        : 0.0f;

    // Single or multi-sided distant hard cliff detection for outdoor slapback echo.
    // Requires a substantial reflective face (hard surface at >= 10 m confirmed by
    // horizontal and/or upper-horizon hit) so low fences and soft foliage stay dry.
    float primaryEchoDist = 0.0f;
    float secondaryEchoDist = 0.0f;
    std::uint8_t distantHardSectors = 0;
    std::uint8_t opposingEchoAxes = 0;

    for (std::size_t i = 0; i < DirectionalRoomAnalysis::kHorizontalRays; ++i) {
        if (!out.wallHitMask[i]) continue;
        const float d = out.wallDistances[i];
        const float refl = out.wallReflectivity[i];
        const float alpha = detail::absorptionFromReflectivity(refl);
        const bool tallFace = horizonMask[i] ||
                              horizonMask[(i + DirectionalRoomAnalysis::kHorizonRays - 1) %
                                          DirectionalRoomAnalysis::kHorizonRays];
        if (d >= 10.0f && alpha <= 0.42f && (tallFace || out.ceilingCoverage >= 0.44f)) {
            ++distantHardSectors;
            if (d > primaryEchoDist) {
                secondaryEchoDist = primaryEchoDist;
                primaryEchoDist = d;
            } else if (d > secondaryEchoDist) {
                secondaryEchoDist = d;
            }
        }
    }
    // Also admit tall horizon cliffs when a slight slope hides level rays.
    for (std::size_t i = 0; i < DirectionalRoomAnalysis::kHorizonRays; ++i) {
        if (!horizonMask[i]) continue;
        const float d = horizonDist[i];
        const float alpha = detail::absorptionFromReflectivity(horizonRefl[i]);
        if (d >= 12.0f && alpha <= 0.40f) {
            if (d > primaryEchoDist) {
                secondaryEchoDist = primaryEchoDist;
                primaryEchoDist = d;
            } else if (d > secondaryEchoDist) {
                secondaryEchoDist = d;
            }
        }
    }
    for (std::size_t axis = 0; axis < 4; ++axis) {
        const std::size_t opp = axis + 4;
        if (out.wallHitMask[axis] && out.wallHitMask[opp]) {
            const float span = out.wallDistances[axis] + out.wallDistances[opp];
            const float a0 = detail::absorptionFromReflectivity(out.wallReflectivity[axis]);
            const float a1 = detail::absorptionFromReflectivity(out.wallReflectivity[opp]);
            const bool rim = horizonMask[axis] || horizonMask[opp] || out.ceilingCoverage >= 0.44f;
            if (span >= 14.0f && a0 <= 0.45f && a1 <= 0.45f && rim) {
                ++opposingEchoAxes;
            }
        }
    }

    // Characteristic physical room dimensions and aperture-weighted Sabine decay.
    float spanX = 0.0f;
    float spanZ = 0.0f;
    float spanY = 0.0f;
    if (out.opposingWallPairs > 0) {
        spanX = out.minLateralSpan;
        spanZ = isRoofedTunnel
            ? std::min(out.corridorLength, std::max(out.minLateralSpan * 4.5f, 24.0f))
            : std::max(out.meanLateralSpan, out.minLateralSpan);
    } else if (out.wallHits >= 2) {
        spanX = 2.0f * out.meanWallDistance;
        spanZ = spanX;
    } else if (shelterStrength > 0.05f) {
        spanX = std::clamp(2.2f * out.meanCeilingHeight, 4.0f, 18.0f);
        spanZ = spanX;
    }

    if (out.verticalSpan > 0.0f) {
        spanY = out.verticalSpan;
    } else if (out.ceilingHits > 0) {
        spanY = std::max(out.meanCeilingHeight * 1.4f, 2.5f);
    } else if (canyonStrength > 0.05f && out.meanHorizonDistance > 0.0f) {
        // Minimum confirmed canyon wall height from the +24 deg horizon hits plus floor.
        spanY = std::max(out.meanHorizonDistance * static_cast<float>(std::sin(kHorizonElev)) +
                             out.floorDistance,
                         4.0f);
    }

    if (spanX > 0.5f && spanY > 0.5f && spanZ > 0.5f) {
        const float volume = spanX * spanY * spanZ;
        const float area = 2.0f * (spanX * spanY + spanY * spanZ + spanX * spanZ);
        if (volume > 0.0f && area > 0.0f && std::isfinite(volume) && std::isfinite(area)) {
            out.characteristicSize = std::clamp(6.0f * volume / area, 1.0f, 160.0f);
            float effectiveAlpha = out.effectiveAbsorption;
            // In a long roofed tunnel, escape occurs only through the small cross-section
            // at the two distant tunnel mouths rather than through the lateral walls.
            if (isRoofedTunnel) {
                const float endArea = 2.0f * spanX * spanY;
                const float mouthFraction = std::clamp(endArea / area, 0.04f, 0.35f);
                const float roofLeak = (1.0f - out.ceilingCoverage) * 0.35f;
                const float tunnelOpen = std::clamp(mouthFraction + roofLeak, 0.04f, 0.80f);
                effectiveAlpha = std::clamp(
                    (1.0f - tunnelOpen) * out.meanAbsorption + tunnelOpen, 0.03f, 1.0f);
                out.effectiveAbsorption = effectiveAlpha;
            }
            float t60 = 0.161f * volume / (area * std::clamp(effectiveAlpha, 0.03f, 0.99f));
            if (out.listenerUnderwater) t60 = std::min(t60, 0.35f);
            out.sabineDecaySeconds = std::clamp(t60, 0.0f, 20.0f);
        }
    }

    // Continuous reverb authority: combines enclosed cavity, roofed tunnel, canyon
    // diffuse early reflection (bounded modestly), and overhead shelter (subtle, short).
    const float cavityReverb = cavityStrength * (0.55f + 0.45f * surfaceHardness);
    const float tunnelReverb = 0.85f * tunnelStrength * (0.55f + 0.45f * surfaceHardness);
    const float canyonReverb = 0.34f * canyonStrength * surfaceHardness;
    const float shelterReverb = 0.26f * shelterStrength;
    // Partial doorway / cave-entrance transition blend when walls and ceiling both exist
    // at moderate coverage.
    const float entranceBlend =
        (out.ceilingCoverage >= 0.20f && out.lateralEnclosure >= 0.25f)
            ? 0.65f * detail::smoothstep01(0.18f, 0.72f, out.ceilingCoverage) *
                  detail::smoothstep01(0.22f, 0.75f, out.lateralEnclosure) *
                  (0.55f + 0.45f * surfaceHardness)
            : 0.0f;

    float revAuth = std::max({cavityReverb, tunnelReverb, canyonReverb,
                              shelterReverb, entranceBlend});
    if (revAuth < 0.03f) {
        revAuth = 0.0f;
        out.sabineDecaySeconds = 0.0f;
    }
    out.reverbAuthority = std::clamp(revAuth, 0.0f, 1.0f);

    // Continuous echo authority:
    //   * Large caves / caverns: strong spacious echo with longer delay & rich feedback.
    //   * Open canyons / ravines / Nether cliffs: crisp wall-to-wall echo even without roof!
    //   * Long hard tunnels: subtle axial slapback when corridor reach is large.
    //   * Single tall hard cliff in open terrain: single clean slapback (low feedback).
    //   * Small rooms, shelters, wool/wood boxes, flat fields, lone trees: zero echo.
    float echoAuth = 0.0f;
    float echoDist = 0.0f;
    float echoSpreadDist = 0.0f;
    float echoFb = 0.0f;

    const bool largeEnclosed =
        cavityStrength >= 0.35f &&
        (out.meanLateralSpan >= 16.0f || out.meanWallDistance >= 10.0f ||
         out.meanCeilingHeight >= 14.0f);

    if (largeEnclosed && surfaceHardness >= 0.45f) {
        const float maxDim = std::max({out.meanWallDistance, 0.5f * out.meanLateralSpan,
                                       0.75f * out.meanCeilingHeight});
        const float sizeFactor = detail::smoothstep01(8.0f, 34.0f, maxDim);
        const float hardFactor = detail::smoothstep01(0.42f, 0.90f, surfaceHardness);
        echoAuth = std::clamp(sizeFactor * hardFactor * (0.45f + 0.55f * cavityStrength),
                              0.0f, 0.90f);
        echoDist = maxDim;
        echoSpreadDist = secondaryEchoDist > 0.0f ? secondaryEchoDist : 0.75f * maxDim;
        echoFb = std::clamp(0.28f + 0.44f * sizeFactor * hardFactor, 0.22f, 0.74f);
    }

    if (opposingEchoAxes >= 1 && canyonStrength >= 0.15f && surfaceHardness >= 0.48f) {
        const float halfSpan = std::max(0.5f * out.meanLateralSpan, primaryEchoDist * 0.75f);
        const float distFactor = detail::smoothstep01(7.0f, 28.0f, halfSpan);
        const float hardFactor = detail::smoothstep01(0.45f, 0.92f, surfaceHardness);
        const float axesFactor = std::clamp(static_cast<float>(opposingEchoAxes) / 2.5f, 0.35f, 1.0f);
        const float canyonEcho = std::clamp(
            0.80f * distFactor * hardFactor * axesFactor * (0.50f + 0.50f * canyonStrength),
            0.0f, 0.82f);
        if (canyonEcho > echoAuth) {
            echoAuth = canyonEcho;
            echoDist = std::max(halfSpan, primaryEchoDist * 0.85f);
            echoSpreadDist = secondaryEchoDist > 0.0f ? secondaryEchoDist : 0.70f * echoDist;
            echoFb = std::clamp(0.26f + 0.36f * axesFactor * hardFactor, 0.22f, 0.64f);
        }
    }

    if (isRoofedTunnel && out.corridorLength >= 28.0f && surfaceHardness >= 0.55f) {
        const float lenFactor = detail::smoothstep01(24.0f, 70.0f, out.corridorLength);
        const float hardFactor = detail::smoothstep01(0.50f, 0.92f, surfaceHardness);
        const float tunnelEcho = std::clamp(0.42f * lenFactor * hardFactor, 0.0f, 0.48f);
        if (tunnelEcho > echoAuth) {
            echoAuth = tunnelEcho;
            echoDist = std::clamp(0.35f * out.corridorLength, 9.0f, 35.0f);
            echoSpreadDist = std::max(out.minLateralSpan, 0.6f * echoDist);
            echoFb = std::clamp(0.22f + 0.24f * hardFactor, 0.18f, 0.48f);
        }
    }

    if (echoAuth < 0.10f && distantHardSectors >= 2 && primaryEchoDist >= 12.0f &&
        surfaceHardness >= 0.55f) {
        // Sheer outdoor cliff face (at least 2 adjacent horizontal sectors hit hard tall
        // rock at 12..90 m): authorizes a realistic single-slap outdoor reflection with
        // low feedback while keeping diffuse indoor reverb at zero.
        const float distAtten = 1.0f - detail::smoothstep01(55.0f, hRange, primaryEchoDist);
        const float rise = detail::smoothstep01(11.0f, 22.0f, primaryEchoDist);
        const float hardFactor = detail::smoothstep01(0.52f, 0.92f, surfaceHardness);
        const float sectorFactor =
            std::clamp(static_cast<float>(distantHardSectors - 1) / 3.0f, 0.30f, 0.85f);
        const float cliffEcho =
            std::clamp(0.50f * rise * (0.35f + 0.65f * distAtten) * hardFactor * sectorFactor,
                       0.0f, 0.50f);
        if (cliffEcho >= 0.06f) {
            echoAuth = cliffEcho;
            echoDist = primaryEchoDist;
            echoSpreadDist = secondaryEchoDist > 0.0f ? secondaryEchoDist : primaryEchoDist;
            echoFb = std::clamp(0.12f + 0.14f * sectorFactor, 0.10f, 0.28f);
        }
    }

    if (out.listenerUnderwater || echoAuth < 0.04f) {
        echoAuth = 0.0f;
        echoDist = 0.0f;
        echoSpreadDist = 0.0f;
        echoFb = 0.0f;
    }
    out.echoAuthority = std::clamp(echoAuth, 0.0f, 1.0f);
    out.echoDistance = echoDist;
    out.echoSpreadDistance = echoSpreadDist;
    out.echoFeedbackTarget = echoFb;

    // Assign readable space archetype for diagnostics and subtle shaping.
    const bool largeCavity =
        cavityStrength >= 0.40f &&
        (out.meanLateralSpan >= 34.0f || out.meanWallDistance >= 20.0f ||
         out.meanCeilingHeight >= 20.0f || out.characteristicSize >= 24.0f);

    if (out.totalHits == 0 ||
        (out.floorHits == 0 && out.wallHits == 0 && out.horizonHits == 0 && out.ceilingHits == 0)) {
        out.spaceKind = AcousticSpaceKind::OpenVoid;
    } else if (isRoofedTunnel && tunnelStrength >= 0.20f) {
        out.spaceKind = AcousticSpaceKind::Tunnel;
    } else if (largeCavity) {
        out.spaceKind = AcousticSpaceKind::LargeCavern;
    } else if (cavityStrength >= 0.28f ||
               (out.ceilingCoverage >= 0.44f && out.lateralEnclosure >= 0.40f)) {
        out.spaceKind = AcousticSpaceKind::EnclosedRoom;
    } else if (canyonStrength >= 0.22f && out.ceilingCoverage < 0.44f) {
        out.spaceKind = AcousticSpaceKind::Canyon;
    } else if (shelterStrength >= 0.18f && out.lateralEnclosure < 0.40f) {
        out.spaceKind = AcousticSpaceKind::Shelter;
    } else if (out.echoAuthority > 0.0f) {
        out.spaceKind = AcousticSpaceKind::Cliff;
    } else {
        out.spaceKind = AcousticSpaceKind::OpenField;
    }

    out.valid = true;
    return out;
}

} // namespace sprbedrock::spr
