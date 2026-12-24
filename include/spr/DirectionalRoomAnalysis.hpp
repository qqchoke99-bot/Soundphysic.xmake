#pragma once

// Additive directional room analysis for SPZR: measures horizontal wall sectors,
// corridor length/width, upper-horizon rim enclosure, overhead ceiling height and
// coverage, and downward floor distance separately alongside the original spherical
// SPR probe and SPP multi-bounce visibility model.
//
// Design invariants:
//   * Deterministic, zero-allocation, noexcept, bounded cost (200 single-leg rays).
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
    unsigned rayCount = 90; // 90 to 200 primary directional samples

    float horizontalRange = 96.0f;  // 56 azimuthal sectors at level elevation
    float horizonRange = 96.0f;     // 56 interleaved sectors at +24 deg elevation
    float ceilingRange = 128.0f;    // 44 upward dome rays (zenith + 18 inner + 25 outer)
    float floorRange = 64.0f;       // 44 downward dome rays (nadir + 18 inner + 25 outer)
    // Ignore listenerBlock handles self-hit; 0.15 m captures 2-block-tall mine
    // ceilings (0.38 m above Bedrock's 1.62 m eye height) and 1-wide shafts (0.5 m).
    float minHitDistance = 0.15f;
};

struct DirectionalRoomAnalysis {
    // Matching even rings preserve opposing pairs and horizon-to-wall mapping.
    static constexpr std::size_t kHorizontalRays = 56;
    static constexpr std::size_t kHorizontalAxes = kHorizontalRays / 2;
    static constexpr std::size_t kHorizonRays = 56;
    static constexpr std::size_t kHorizonAxes = kHorizonRays / 2;
    static constexpr std::size_t kCeilingInnerRays = 18;
    static constexpr std::size_t kCeilingOuterRays = 25;
    static constexpr std::size_t kCeilingRays = 1 + kCeilingInnerRays + kCeilingOuterRays;
    static constexpr std::size_t kFloorInnerRays = 18;
    static constexpr std::size_t kFloorOuterRays = 25;
    static constexpr std::size_t kFloorRays = 1 + kFloorInnerRays + kFloorOuterRays;
    static constexpr std::size_t kTotalRays =
        kHorizontalRays + kHorizonRays + kCeilingRays + kFloorRays; // 200

    bool valid = false;
    std::uint32_t raysCast = 0;
    std::uint32_t totalHits = 0;

    // Horizontal (level wall ring, 56 sectors = 28 opposing axes)
    std::array<float, kHorizontalRays> wallDistances{};
    std::array<bool, kHorizontalRays> wallHitMask{};
    std::array<bool, kHorizontalRays> cliffHitMask{};
    std::array<float, kHorizontalRays> wallReflectivity{};
    std::uint8_t wallHits = 0;
    std::uint8_t cliffHits = 0;             // tall, grounded, deep-backed, continuous cliff faces
    std::uint8_t wallUnresolved = 0;        // missed within horizontalRange
    std::uint8_t opposingWallPairs = 0;     // 0..28 axes with continuous walls on both sides
    std::uint8_t opposingCliffPairs = 0;    // 0..28 axes with sheer cliffs on both sides
    std::uint8_t openCorridorAxes = 0;      // 0..28 axes with >= 1 long/unresolved end
    float wallCoverage = 0.0f;              // 0..1
    float cliffCoverage = 0.0f;             // 0..1
    float nearWallCoverage = 0.0f;          // fraction within 24 m
    float minWallDistance = 0.0f;
    float maxWallDistance = 0.0f;
    float meanWallDistance = 0.0f;
    float minLateralSpan = 0.0f;            // narrowest opposing-wall separation
    float meanLateralSpan = 0.0f;           // average opposing-wall separation
    float minCliffSpan = 0.0f;              // narrowest opposing-cliff separation
    float meanCliffSpan = 0.0f;             // average opposing-cliff separation
    float corridorLength = 0.0f;            // longest axis span; unresolved rays use range
    float confirmedCorridorSpan = 0.0f;     // longest axis with walls confirmed at both ends
    bool corridorLengthFullyResolved = false; // winning longest axis has both wall hits
    float corridorAspect = 1.0f;            // corridorLength / minLateralSpan

    // Upper-horizon (+24 deg interleaved ring, detects cliff rims, domes, doorways)
    std::uint8_t horizonHits = 0;
    std::uint8_t cliffRimHits = 0;          // deep-backed tall cliff rims (excludes foliage)
    std::uint8_t horizonUnresolved = 0;
    std::uint8_t opposingHorizonPairs = 0;
    std::uint8_t opposingCliffRimPairs = 0;
    float horizonCoverage = 0.0f;           // 0..1
    float cliffRimCoverage = 0.0f;          // 0..1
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

struct WallHitProfile {
    bool structuralWall = false;  // laterally continuous grounded/roofed boundary (not a trunk/leaf)
    bool sheerCliff = false;      // tall (>=8m), grounded, deep-backed, continuous outdoor cliff face
    bool floatingCanopy = false;  // mid-air thin layer (e.g. tree foliage) with air below & above
    bool deepRock = false;        // backed by >=4 blocks of solid terrain mass
};

inline bool probeSolid(const IBlockWorld& world, int x, int y, int z) noexcept {
    return world.sturdyFace(BlockPos{x, y, z}, Vec3{0.0, 1.0, 0.0});
}

// O(1) voxel-neighborhood check (no raycasts) separating real room walls, cave walls,
// and tall canyon/mountain cliffs from forest tree trunks, floating leaf crowns, and
// gentle low outdoor hills — even when the platform block adapter reports uniform
// default reflectivity for every solid block.
inline WallHitProfile classifyWallHit(const IBlockWorld& world, const RayHit& hit) noexcept {
    WallHitProfile p{};
    const BlockPos b = hit.block;
    const int inX = hit.normal.x < -0.5 ? 1 : (hit.normal.x > 0.5 ? -1 : 0);
    const int inZ = hit.normal.z < -0.5 ? 1 : (hit.normal.z > 0.5 ? -1 : 0);
    const int tanX = (inX != 0 || inZ != 0) ? -inZ : 1;
    const int tanZ = (inX != 0 || inZ != 0) ?  inX : 0;

    // 1. Lateral continuity: >= 3 contiguous blocks along the wall plane rejects 1x1
    // and 2x2 tree trunks, fence posts, and narrow pillars while preserving room walls
    // (including corners), tunnels, caves, and cliffs.
    const bool l1 = probeSolid(world, b.x - tanX, b.y, b.z - tanZ);
    const bool r1 = probeSolid(world, b.x + tanX, b.y, b.z + tanZ);
    const bool l2 = l1 && probeSolid(world, b.x - 2 * tanX, b.y, b.z - 2 * tanZ);
    const bool r2 = r1 && probeSolid(world, b.x + 2 * tanX, b.y, b.z + 2 * tanZ);
    bool lateral = (l1 && r1) || l2 || r2;

    // Backed by solid terrain (rejects 2x2 trunks and 1-block exterior walls for cliffs,
    // and rescues 1-block protruding stones on jagged natural cave walls).
    const bool back1 = (inX != 0 || inZ != 0) && probeSolid(world, b.x + inX, b.y, b.z + inZ);
    const bool back2 = back1 && probeSolid(world, b.x + 2 * inX, b.y, b.z + 2 * inZ);
    const bool back3 = back2 && probeSolid(world, b.x + 3 * inX, b.y, b.z + 3 * inZ);
    p.deepRock = back3;
    if (!lateral && back2) {
        for (int depth = 1; depth <= (back3 ? 3 : 1) && !lateral; ++depth) {
            const int rx = b.x + depth * inX;
            const int rz = b.z + depth * inZ;
            lateral = probeSolid(world, rx - tanX, b.y, rz - tanZ) &&
                      probeSolid(world, rx + tanX, b.y, rz + tanZ);
        }
    }

    // 2. Vertical continuity: tree leaf crowns float 3-8 m above ground with open air
    // underneath AND open sky within 4-5 blocks above.
    const bool down1 = probeSolid(world, b.x, b.y - 1, b.z) ||
                       (back1 && probeSolid(world, b.x + inX, b.y - 1, b.z + inZ));
    const bool down2 = down1 && (probeSolid(world, b.x, b.y - 2, b.z) ||
                                 (back1 && probeSolid(world, b.x + inX, b.y - 2, b.z + inZ)));
    const bool down3 = down2 && (probeSolid(world, b.x, b.y - 3, b.z) ||
                                 (back1 && probeSolid(world, b.x + inX, b.y - 3, b.z + inZ)));
    const bool above5 = probeSolid(world, b.x, b.y + 5, b.z) ||
                        (back1 && probeSolid(world, b.x + inX, b.y + 5, b.z + inZ));

    if (!down3 && !above5) {
        // Distinguish a grounded architectural wall (solid down to floor at y-1, y-2)
        // from a floating 2-3 block leaf canopy (air at y-1, y-2, or y-3 with open sky above).
        if (!down2) {
            p.floatingCanopy = true;
            return p;
        }
    }

    // Real room, house, tunnel, and cave walls extend at least 2 blocks above eye height
    // (to meet the roof/ceiling or upper wall); low 1..3-block outdoor terrain mounds,
    // fences, hedges, and curbs end right at eye level under open sky.
    const bool wallHeight =
        probeSolid(world, b.x, b.y + 2, b.z) ||
        probeSolid(world, b.x + inX, b.y + 2, b.z + inZ) ||
        (back2 && probeSolid(world, b.x + 2 * inX, b.y + 2, b.z + 2 * inZ));

    p.structuralWall = wallHeight && lateral && (down2 || above5);
    if (!p.structuralWall) return p;

    // 3. Sheer outdoor cliff check (required for open-sky Canyon / Cliff classification
    // and outdoor Echo): must be continuously grounded, >= 4 blocks deep, and rise at
    // least 8 blocks above the hit as solid backed rock (rejects 2-6 block hills,
    // hillsides topped by trees, 1-block house exterior walls, and shallow pits).
    if (down2 && back3) {
        const bool mid4 =
            probeSolid(world, b.x, b.y + 4, b.z) ||
            probeSolid(world, b.x + inX, b.y + 4, b.z + inZ);
        const bool mid6 =
            mid4 && (probeSolid(world, b.x, b.y + 6, b.z) ||
                     probeSolid(world, b.x + inX, b.y + 6, b.z + inZ) ||
                     probeSolid(world, b.x + 2 * inX, b.y + 6, b.z + 2 * inZ));
        const bool mid7Wall =
            mid6 &&
            probeSolid(world, b.x + inX + tanX, b.y + 7, b.z + inZ + tanZ) &&
            probeSolid(world, b.x + inX - tanX, b.y + 7, b.z + inZ - tanZ) &&
            probeSolid(world, b.x + 3 * inX, b.y + 7, b.z + 3 * inZ);
        const bool tall9 =
            mid7Wall &&
            ((probeSolid(world, b.x, b.y + 9, b.z) &&
              probeSolid(world, b.x + 2 * inX, b.y + 9, b.z + 2 * inZ)) ||
             (probeSolid(world, b.x + inX, b.y + 9, b.z + inZ) &&
              probeSolid(world, b.x + 3 * inX, b.y + 9, b.z + 3 * inZ)));
        p.sheerCliff = tall9;
    }
    return p;
}

struct HorizonHitProfile {
    bool validRim = false;     // continuous wall/arch upper boundary (excludes foliage & trunks)
    bool cliffRim = false;     // deep-backed tall outdoor cliff/ravine rim
};

inline HorizonHitProfile classifyHorizonHit(const IBlockWorld& world,
                                            const RayHit& hit) noexcept {
    HorizonHitProfile p{};
    const BlockPos b = hit.block;
    const int inX = hit.normal.x < -0.5 ? 1 : (hit.normal.x > 0.5 ? -1 : 0);
    const int inZ = hit.normal.z < -0.5 ? 1 : (hit.normal.z > 0.5 ? -1 : 0);
    const int tanX = (inX != 0 || inZ != 0) ? -inZ : 1;
    const int tanZ = (inX != 0 || inZ != 0) ?  inX : 0;

    const bool back1 = (inX != 0 || inZ != 0) && probeSolid(world, b.x + inX, b.y, b.z + inZ);
    const bool back2 = back1 && probeSolid(world, b.x + 2 * inX, b.y, b.z + 2 * inZ);
    const bool back3 = back2 && probeSolid(world, b.x + 3 * inX, b.y, b.z + 3 * inZ);

    // Floating canopy filter: +24 deg rays in forests routinely hit oak/birch/jungle
    // leaf crowns 4-9 m above ground, which have open air below (y-3) AND sky above (y+5).
    const bool down1 = probeSolid(world, b.x, b.y - 1, b.z) ||
                       (back1 && probeSolid(world, b.x + inX, b.y - 1, b.z + inZ));
    const bool down3 = down1 && (probeSolid(world, b.x, b.y - 3, b.z) ||
                                 (back1 && probeSolid(world, b.x + inX, b.y - 3, b.z + inZ)));
    const bool above5 = probeSolid(world, b.x, b.y + 5, b.z) ||
                        (back1 && probeSolid(world, b.x + inX, b.y + 5, b.z + inZ));
    if (!down3 && !above5) {
        return p; // Floating tree canopy or low detached overhang: never a canyon rim.
    }

    const bool l1 = probeSolid(world, b.x - tanX, b.y, b.z - tanZ);
    const bool r1 = probeSolid(world, b.x + tanX, b.y, b.z + tanZ);
    const bool l2 = l1 && probeSolid(world, b.x - 2 * tanX, b.y, b.z - 2 * tanZ);
    const bool r2 = r1 && probeSolid(world, b.x + 2 * tanX, b.y, b.z + 2 * tanZ);
    bool lateral = (l1 && r1) || l2 || r2;
    if (!lateral && back2) {
        lateral = probeSolid(world, b.x + inX - tanX, b.y, b.z + inZ - tanZ) &&
                  probeSolid(world, b.x + inX + tanX, b.y, b.z + inZ + tanZ);
    }
    if (!lateral) return p; // Tree trunk / branch / pillar.

    p.validRim = true;
    const bool above3 = above5 ||
                        probeSolid(world, b.x, b.y + 3, b.z) ||
                        (back2 && probeSolid(world, b.x + 2 * inX, b.y + 3, b.z + 2 * inZ));
    p.cliffRim = down3 && back3 && above3;
    return p;
}

} // namespace detail

inline DirectionalRoomAnalysis measureDirectionalRoom(
    const IBlockWorld& world, Vec3 listener,
    const DirectionalRoomSettings& settings = {}) noexcept {
    DirectionalRoomAnalysis out;
    if (!std::isfinite(listener.x) || !std::isfinite(listener.y) || !std::isfinite(listener.z))
        return out;

    const std::size_t count = std::clamp(settings.rayCount, 90u, 200u);
    // Keep opposing wall/horizon pairs, and split remaining samples between domes.
    // Use multiples of four so both world axes are always sampled exactly.
    // An even but non-fourfold ring can miss the axis of a narrow straight
    // north/south tunnel, classifying it as a small room at higher quality.
    const std::size_t horizontalRays = 24 + 4 * (((count - 90) * 8 + 55) / 110);
    const std::size_t horizontalAxes = horizontalRays / 2;
    const std::size_t horizonRays = horizontalRays;
    const std::size_t horizonAxes = horizonRays / 2;
    const std::size_t remaining = count - 2 * horizontalRays;
    const std::size_t ceilingRays = (remaining + 1) / 2;
    const std::size_t floorRays = remaining / 2;
    const std::size_t ceilingInnerRays = ((ceilingRays - 1) * 42 + 50) / 100;
    const std::size_t ceilingOuterRays = ceilingRays - 1 - ceilingInnerRays;
    const std::size_t floorInnerRays = ((floorRays - 1) * 42 + 50) / 100;
    const std::size_t floorOuterRays = floorRays - 1 - floorInnerRays;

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

    const auto nearestWallSector = [horizontalRays](double azRad) noexcept -> std::size_t {
        constexpr double kTwoPi = 2.0 * kPi;
        double norm = std::fmod(azRad, kTwoPi);
        if (norm < 0.0) norm += kTwoPi;
        const auto idx = static_cast<std::size_t>(std::llround(
            norm * static_cast<double>(horizontalRays) / kTwoPi));
        return idx % horizontalRays;
    };

    // 1. Horizontal wall ring: 56 level sectors across 360 deg.
    // If a ray clips a thin 1-block cave stalagmite/pillar or tree trunk, step past
    // it once so real cave/room walls behind pillars stay continuously resolved while
    // open forests still resolve cleanly to free field.
    double wallDistSum = 0.0;
    std::uint8_t nearWalls = 0;
    std::uint8_t deepRockWalls = 0;
    float minWall = hRange;
    float maxWall = 0.0f;
    std::size_t clearestSector = 0;
    float clearestDist = 0.0f;

    for (std::size_t i = 0; i < horizontalRays; ++i) {
        const double az = (2.0 * kPi * static_cast<double>(i)) /
                          static_cast<double>(horizontalRays);
        const Vec3 dir{std::cos(az), 0.0, std::sin(az)};
        const Vec3 endPoint = listener + dir * static_cast<double>(hRange);
        RayHit hit = world.raycast(listener, endPoint, &listenerBlock);
        ++out.raysCast;
        if (hit.hit) {
            double d = (hit.point - listener).length();
            if (std::isfinite(d) && d >= static_cast<double>(minHit)) {
                const float rawDf = std::min(static_cast<float>(d), hRange);
                // Track clearest obstacle-free sector against first raw hit so the
                // virtual probe never lands inside a nearby trunk, fence, or pillar.
                if (rawDf > clearestDist) {
                    clearestDist = rawDf;
                    clearestSector = i;
                }
                auto prof = detail::classifyWallHit(world, hit);
                if (!prof.structuralWall && d + 2.5 < static_cast<double>(hRange)) {
                    // Step past thin foreground pillar/stalagmite/trunk to detect any
                    // true room or cave wall directly behind it.
                    const Vec3 resume = hit.point + dir * 1.75;
                    const BlockPos skipBlock = hit.block;
                    const RayHit second = world.raycast(resume, endPoint, &skipBlock);
                    ++out.raysCast;
                    if (second.hit) {
                        const double d2 = (second.point - listener).length();
                        if (std::isfinite(d2) && d2 > d) {
                            const auto prof2 = detail::classifyWallHit(world, second);
                            if (prof2.structuralWall) {
                                hit = second;
                                d = d2;
                                prof = prof2;
                            }
                        }
                    }
                }
                if (prof.structuralWall) {
                    const float df = std::min(static_cast<float>(d), hRange);
                    out.wallHitMask[i] = true;
                    out.cliffHitMask[i] = prof.sheerCliff;
                    out.wallDistances[i] = df;
                    out.wallReflectivity[i] = sampleSurface(hit, 1.25);
                    ++out.wallHits;
                    if (prof.sheerCliff) ++out.cliffHits;
                    if (prof.deepRock) ++deepRockWalls;
                    ++out.totalHits;
                    if (df <= 24.0f) ++nearWalls;
                    wallDistSum += static_cast<double>(df);
                    minWall = std::min(minWall, df);
                    maxWall = std::max(maxWall, df);
                    continue;
                }
                // Tree trunks, fence posts, and floating leaf crowns scatter sound into
                // open air rather than enclosing a room or forming a canyon/echo wall.
                out.wallHitMask[i] = false;
                out.cliffHitMask[i] = false;
                out.wallDistances[i] = hRange;
                out.wallReflectivity[i] = 0.0f;
                ++out.wallUnresolved;
                continue;
            }
        }
        out.wallHitMask[i] = false;
        out.cliffHitMask[i] = false;
        out.wallDistances[i] = hRange;
        out.wallReflectivity[i] = 0.0f;
        ++out.wallUnresolved;
        if (hRange > clearestDist) {
            clearestDist = hRange;
            clearestSector = i;
        }
    }

    out.wallCoverage = static_cast<float>(out.wallHits) /
                       static_cast<float>(horizontalRays);
    out.cliffCoverage = static_cast<float>(out.cliffHits) /
                        static_cast<float>(horizontalRays);
    out.nearWallCoverage = static_cast<float>(nearWalls) /
                           static_cast<float>(horizontalRays);
    if (out.wallHits > 0) {
        out.minWallDistance = minWall;
        out.maxWallDistance = maxWall;
        out.meanWallDistance =
            static_cast<float>(wallDistSum / static_cast<double>(out.wallHits));
    }

    if (clearestDist > 0.35f) {
        const double az = (2.0 * kPi * static_cast<double>(clearestSector)) /
                          static_cast<double>(horizontalRays);
        const double step = std::min(0.75, static_cast<double>(clearestDist) * 0.45);
        out.clearProbeOffset = Vec3{std::cos(az) * step, 0.0, std::sin(az) * step};
    }

    // Opposing wall/cliff pairs and corridor aspect across all 28 horizontal axes.
    float minPair = 2.0f * hRange;
    float pairSum = 0.0f;
    float minCliffPair = 2.0f * hRange;
    float cliffPairSum = 0.0f;
    float maxAxis = 0.0f;
    for (std::size_t axis = 0; axis < horizontalAxes; ++axis) {
        const std::size_t opp = axis + horizontalAxes;
        const float dA = out.wallDistances[axis];
        const float dB = out.wallDistances[opp];
        const bool hitA = out.wallHitMask[axis];
        const bool hitB = out.wallHitMask[opp];
        const float axisSpan = dA + dB;
        if (axisSpan > maxAxis) {
            maxAxis = axisSpan;
            out.corridorLengthFullyResolved = hitA && hitB;
        }
        if (hitA && hitB) {
            out.confirmedCorridorSpan = std::max(out.confirmedCorridorSpan, axisSpan);
            ++out.opposingWallPairs;
            minPair = std::min(minPair, axisSpan);
            pairSum += axisSpan;
            if (out.cliffHitMask[axis] && out.cliffHitMask[opp]) {
                ++out.opposingCliffPairs;
                minCliffPair = std::min(minCliffPair, axisSpan);
                cliffPairSum += axisSpan;
            }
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
    if (out.opposingCliffPairs > 0) {
        out.minCliffSpan = minCliffPair;
        out.meanCliffSpan = cliffPairSum / static_cast<float>(out.opposingCliffPairs);
    }

    // 2. Upper-horizon ring: 56 interleaved sectors at +24 deg elevation.
    // Filters out floating forest leaf canopies and isolated tree trunks so open-sky
    // woods never masquerade as rocky canyons or cliff rims, while stepping past thin
    // stalactites so cave arches stay continuously resolved.
    constexpr double kHorizonElev = 24.0 * (kPi / 180.0);
    std::array<bool, DirectionalRoomAnalysis::kHorizonRays> horizonMask{};
    std::array<bool, DirectionalRoomAnalysis::kHorizonRays> cliffRimMask{};
    std::array<float, DirectionalRoomAnalysis::kHorizonRays> horizonDist{};
    std::array<float, DirectionalRoomAnalysis::kHorizonRays> horizonRefl{};
    double horizonDistSum = 0.0;

    for (std::size_t i = 0; i < horizonRays; ++i) {
        const double az = (2.0 * kPi * (static_cast<double>(i) + 0.5)) /
                          static_cast<double>(horizonRays);
        const Vec3 dir = detail::azimuthElevationDir(az, kHorizonElev);
        const Vec3 endPoint = listener + dir * static_cast<double>(uRange);
        RayHit hit = world.raycast(listener, endPoint, &listenerBlock);
        ++out.raysCast;
        if (hit.hit) {
            double d = (hit.point - listener).length();
            if (std::isfinite(d) && d >= static_cast<double>(minHit)) {
                const std::size_t nearSec = nearestWallSector(az);
                const std::size_t nearPrev =
                    (nearSec + horizontalRays - 1) %
                    horizontalRays;
                const std::size_t nearNext =
                    (nearSec + 1) % horizontalRays;
                const bool backedByWall = out.wallHitMask[nearSec] ||
                                          out.wallHitMask[nearPrev] ||
                                          out.wallHitMask[nearNext];
                const bool verticalFace = std::abs(hit.normal.y) < 0.5;
                if (verticalFace || backedByWall) {
                    auto hProf = detail::classifyHorizonHit(world, hit);
                    if (!hProf.validRim && backedByWall &&
                        d + 2.5 < static_cast<double>(uRange)) {
                        const BlockPos skipBlock = hit.block;
                        const RayHit second =
                            world.raycast(hit.point + dir * 1.75, endPoint, &skipBlock);
                        ++out.raysCast;
                        if (second.hit) {
                            const double d2 = (second.point - listener).length();
                            if (std::isfinite(d2) && d2 > d) {
                                const auto hProf2 = detail::classifyHorizonHit(world, second);
                                if (hProf2.validRim) {
                                    hit = second;
                                    d = d2;
                                    hProf = hProf2;
                                }
                            }
                        }
                    }
                    if (hProf.validRim) {
                        const float df = std::min(static_cast<float>(d), uRange);
                        horizonMask[i] = true;
                        cliffRimMask[i] = hProf.cliffRim;
                        horizonDist[i] = df;
                        horizonRefl[i] = sampleSurface(hit, 1.15);
                        ++out.horizonHits;
                        if (hProf.cliffRim) ++out.cliffRimHits;
                        ++out.totalHits;
                        horizonDistSum += static_cast<double>(df);
                        continue;
                    }
                }
            }
        }
        horizonDist[i] = uRange;
        ++out.horizonUnresolved;
    }
    out.horizonCoverage = static_cast<float>(out.horizonHits) /
                          static_cast<float>(horizonRays);
    out.cliffRimCoverage = static_cast<float>(out.cliffRimHits) /
                           static_cast<float>(horizonRays);
    if (out.horizonHits > 0) {
        out.meanHorizonDistance =
            static_cast<float>(horizonDistSum / static_cast<double>(out.horizonHits));
    }
    for (std::size_t axis = 0; axis < horizonAxes; ++axis) {
        const std::size_t opp = axis + horizonAxes;
        if (horizonMask[axis] && horizonMask[opp]) ++out.opposingHorizonPairs;
        if (cliffRimMask[axis] && cliffRimMask[opp]) ++out.opposingCliffRimPairs;
    }

    // 3. Vertical upward dome: 44 rays across the entire overhead hemisphere
    // (1 zenith + 18 inner rays at 68 deg elevation + 25 outer rays at 48 deg elevation).
    // Accurately captures flat roofs, vaulted/stair-stepped voxel cave arches, stacked
    // multi-level caves, and alcoves while keeping sheer open-top canyons and multi-layer
    // forest tree crowns strictly separate.
    constexpr double kInnerElev = 68.0 * (kPi / 180.0);  // 22 deg from zenith (18 rays)
    constexpr double kOuterElev = 48.0 * (kPi / 180.0);  // 42 deg from zenith (25 rays)
    std::array<Vec3, 64> ceilDirs{};
    std::array<std::size_t, 64> ceilWallSec{};
    ceilDirs[0] = Vec3{0.0, 1.0, 0.0};
    ceilWallSec[0] = 0;
    for (std::size_t k = 0; k < ceilingInnerRays; ++k) {
        const double azInner = (2.0 * kPi * static_cast<double>(k)) /
                               static_cast<double>(ceilingInnerRays);
        ceilDirs[1 + k] = detail::azimuthElevationDir(azInner, kInnerElev);
        ceilWallSec[1 + k] = nearestWallSector(azInner);
    }
    for (std::size_t k = 0; k < ceilingOuterRays; ++k) {
        const double azOuter =
            (2.0 * kPi * (static_cast<double>(k) + 0.5)) /
            static_cast<double>(ceilingOuterRays);
        const std::size_t slot = 1 + ceilingInnerRays + k;
        ceilDirs[slot] = detail::azimuthElevationDir(azOuter, kOuterElev);
        ceilWallSec[slot] = nearestWallSector(azOuter);
    }

    double ceilHeightSum = 0.0;
    float minCeil = cRange;
    float maxCeil = 0.0f;
    for (std::size_t i = 0; i < ceilingRays; ++i) {
        const Vec3 dir = ceilDirs[i];
        const Vec3 endPoint = listener + dir * static_cast<double>(cRange);
        RayHit hit = world.raycast(listener, endPoint, &listenerBlock);
        ++out.raysCast;
        // Step past isolated 1x1 cave stalactites/pillars so overhead dome rays always
        // measure the true room or cave ceiling behind them.
        if (hit.hit) {
            const BlockPos fb = hit.block;
            const int lateralNeighbors =
                (detail::probeSolid(world, fb.x + 1, fb.y, fb.z) ? 1 : 0) +
                (detail::probeSolid(world, fb.x - 1, fb.y, fb.z) ? 1 : 0) +
                (detail::probeSolid(world, fb.x, fb.y, fb.z + 1) ? 1 : 0) +
                (detail::probeSolid(world, fb.x, fb.y, fb.z - 1) ? 1 : 0);
            const double fd = (hit.point - listener).length();
            if (i > 0 && lateralNeighbors == 0 && fd + 2.0 < static_cast<double>(cRange)) {
                const RayHit second = world.raycast(hit.point + dir * 1.5, endPoint, &fb);
                ++out.raysCast;
                if (second.hit) hit = second;
            }
        }
        if (hit.hit) {
            const double d = (hit.point - listener).length();
            if (std::isfinite(d) && d >= static_cast<double>(minHit)) {
                const BlockPos cb = hit.block;
                const double dx = hit.point.x - listener.x;
                const double dz = hit.point.z - listener.z;
                const float horizR = static_cast<float>(std::sqrt(dx * dx + dz * dz));
                const std::size_t ws = ceilWallSec[i];
                const bool downwardFace = hit.normal.y < -0.35;
                // Side-face hit stepping inward relative to the eye-level wall at that azimuth.
                const bool overhangingStep =
                    (i > 0) && (!out.wallHitMask[ws] || horizR + 0.6f < out.wallDistances[ws]);
                // Stair-stepped voxel cave roof check: diagonal dome rays frequently strike
                // the vertical side face (normal.y == 0) of a cave ceiling step even when an
                // upper cave alcove widens past eye-level wall distance. A true cave arch
                // steps inward immediately above in the outward-normal direction, whereas a
                // sheer open-top canyon wall stays open air in front of the wall face.
                const int outX = hit.normal.x > 0.5 ? 1 : (hit.normal.x < -0.5 ? -1 : 0);
                const int outZ = hit.normal.z > 0.5 ? 1 : (hit.normal.z < -0.5 ? -1 : 0);
                const bool steppedCaveArch =
                    (i > 0) && (outX != 0 || outZ != 0) &&
                    (detail::probeSolid(world, cb.x + outX, cb.y + 1, cb.z + outZ) ||
                     detail::probeSolid(world, cb.x + outX, cb.y + 2, cb.z + outZ) ||
                     detail::probeSolid(world, cb.x + 2 * outX, cb.y + 2, cb.z + 2 * outZ));
                // In a sealed chamber/cave (zenith confirmed a real overhead roof and
                // structural walls surround the listener), cone rays terminating in the
                // upper cave walls confirm the chamber stays roofed rather than open to sky.
                const bool enclosedUpperShaft =
                    (i > 0) && out.zenithHit && out.wallCoverage >= 0.42f &&
                    out.opposingWallPairs >= 2 &&
                    (hit.point.y - listener.y) >= 0.42 * static_cast<double>(out.zenithDistance);
                if (i == 0 || downwardFace || overhangingStep || steppedCaveArch ||
                    enclosedUpperShaft) {
                    // Reject surface multi-layer tree crowns (2-4 blocks of leaves floating
                    // below open sky) while preserving:
                    //   * 1-block flat porch/house roofs,
                    //   * caves with >=5 blocks continuous stone overburden,
                    //   * stacked multi-level caves (thin 2-4 block ceiling with thick
                    //     overworld stone higher above or full cave wall+rim enclosure),
                    //   * enclosed houses with pitched/attic roofs.
                    const bool continuousOverburden =
                        detail::probeSolid(world, cb.x, cb.y + 1, cb.z) &&
                        detail::probeSolid(world, cb.x, cb.y + 2, cb.z) &&
                        detail::probeSolid(world, cb.x, cb.y + 3, cb.z) &&
                        detail::probeSolid(world, cb.x, cb.y + 5, cb.z);
                    const bool deepUndergroundStrata =
                        (detail::probeSolid(world, cb.x, cb.y + 10, cb.z) &&
                         detail::probeSolid(world, cb.x, cb.y + 12, cb.z) &&
                         detail::probeSolid(world, cb.x, cb.y + 15, cb.z)) ||
                        (detail::probeSolid(world, cb.x, cb.y + 18, cb.z) &&
                         detail::probeSolid(world, cb.x, cb.y + 21, cb.z) &&
                         detail::probeSolid(world, cb.x, cb.y + 24, cb.z)) ||
                        (detail::probeSolid(world, cb.x, cb.y + 28, cb.z) &&
                         detail::probeSolid(world, cb.x, cb.y + 32, cb.z) &&
                         detail::probeSolid(world, cb.x, cb.y + 36, cb.z));
                    const bool enclosedCaveOrHouse =
                        (out.wallCoverage >= 0.55f && out.horizonCoverage >= 0.45f) ||
                        (out.wallCoverage >= 0.70f &&
                         out.opposingWallPairs >=
                             (horizontalAxes * 2) / 3 &&
                         out.meanWallDistance > 0.0f && out.meanWallDistance <= 12.0f);
                    const bool multiLayerCrown =
                        !continuousOverburden && !deepUndergroundStrata && !enclosedCaveOrHouse &&
                        (detail::probeSolid(world, cb.x, cb.y + 1, cb.z) ||
                         (out.wallCoverage < 0.55f &&
                          (detail::probeSolid(world, cb.x + 1, cb.y + 1, cb.z) ||
                           detail::probeSolid(world, cb.x - 1, cb.y + 1, cb.z) ||
                           detail::probeSolid(world, cb.x, cb.y + 1, cb.z + 1) ||
                           detail::probeSolid(world, cb.x, cb.y + 1, cb.z - 1))));
                    if (!multiLayerCrown) {
                        const float rawHeight =
                            static_cast<float>(std::max(hit.point.y - listener.y, d * dir.y));
                        const float height = std::clamp(
                            (enclosedUpperShaft && !downwardFace && !steppedCaveArch)
                                ? std::max(rawHeight, out.zenithDistance)
                                : rawHeight,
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
        }
        ++out.ceilingUnresolved;
    }
    out.ceilingCoverage = static_cast<float>(out.ceilingHits) /
                          static_cast<float>(ceilingRays);
    if (out.ceilingHits > 0) {
        out.minCeilingHeight = minCeil;
        out.maxCeilingHeight = maxCeil;
        out.meanCeilingHeight =
            static_cast<float>(ceilHeightSum / static_cast<double>(out.ceilingHits));
    }

    // 4. Vertical downward dome: 44 rays (nadir + 18 inner at -68 deg + 25 outer at -48 deg).
    // Accurately resolves cave floor ledges, underground chasms, and stairs while keeping
    // lower reflectivity weight so bare open ground alone never dominates room absorption.
    constexpr double kFloorInnerElev = -68.0 * (kPi / 180.0);
    constexpr double kFloorOuterElev = -48.0 * (kPi / 180.0);
    std::array<Vec3, 64> floorDirs{};
    floorDirs[0] = Vec3{0.0, -1.0, 0.0};
    for (std::size_t k = 0; k < floorInnerRays; ++k) {
        const double azFloor = (2.0 * kPi * static_cast<double>(k)) /
                               static_cast<double>(floorInnerRays);
        floorDirs[1 + k] = detail::azimuthElevationDir(azFloor, kFloorInnerElev);
    }
    for (std::size_t k = 0; k < floorOuterRays; ++k) {
        const double azFloor =
            (2.0 * kPi * (static_cast<double>(k) + 0.5)) /
            static_cast<double>(floorOuterRays);
        floorDirs[1 + floorInnerRays + k] =
            detail::azimuthElevationDir(azFloor, kFloorOuterElev);
    }

    double floorDropSum = 0.0;
    float minFloor = fRange;
    float maxFloor = 0.0f;
    for (std::size_t i = 0; i < floorRays; ++i) {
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
                        static_cast<float>(floorRays);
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
    const float pairRatio =
        static_cast<float>(out.opposingWallPairs) /
        static_cast<float>(horizontalAxes);
    const float cliffPairRatio =
        static_cast<float>(out.opposingCliffPairs) /
        static_cast<float>(horizontalAxes);
    const float cliffRimPairRatio =
        static_cast<float>(out.opposingCliffRimPairs) /
        static_cast<float>(horizonAxes);

    // Boundary solid fraction across all 6 faces of a reference enclosure:
    //   4 lateral walls (weight 0.56), 1 roof (weight 0.30), 1 floor (weight 0.14).
    // Floor contributes only in proportion to overhead/lateral opposition so flat
    // open ground cannot trap acoustic energy by itself. Inside huge sealed caverns
    // where both the 360-deg wall ring and overhead ceiling dome resolve, +24 deg
    // horizon rays that outrun the shorter upper-horizon range represent distant upper
    // cavern walls rather than open-sky leaks.
    const float floorOpposition =
        std::clamp(std::max(out.ceilingCoverage, out.lateralEnclosure), 0.0f, 1.0f);
    const float enclosedWallSolid =
        std::max(out.lateralEnclosure, out.wallCoverage * out.ceilingCoverage);
    const float solidBoundaryFraction = std::clamp(
        0.56f * enclosedWallSolid +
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

    // Canyon / ravine / tall-walled chasm: strictly requires verified sheer cliffs
    // (>= 8 m tall, grounded, >= 4 blocks deep, laterally continuous) with real canyon
    // separation (>= 8 m). Forests, tree canopies, low hills, villages, and 1x1 open
    // dig pits stay strictly at zero canyonStrength.
    const float canyonOpposition =
        std::max(detail::smoothstep01(0.20f, 0.75f, cliffPairRatio),
                 detail::smoothstep01(0.20f, 0.75f, cliffRimPairRatio));
    const float canyonRim =
        detail::smoothstep01(0.22f, 0.72f, out.cliffRimCoverage);
    const float canyonWalls =
        detail::smoothstep01(0.32f, 0.85f, out.cliffCoverage);
    const float canyonSpanGate = (out.opposingCliffPairs > 0 && out.minCliffSpan >= 8.0f)
        ? detail::smoothstep01(8.0f, 16.0f, out.minCliffSpan)
        : 0.0f;
    const float canyonStrength =
        canyonSpanGate * canyonOpposition * (0.45f * canyonWalls + 0.55f * canyonRim);

    // Full 3D cavity coupling (rooms, houses, caves, and massive underground caverns).
    // Uses smooth wide onset (0.20..0.82 ceiling, 0.28..0.85 lateral) so jagged caves
    // with small skylights or alcoves transition continuously rather than dropping out.
    const float cavityStrength =
        detail::smoothstep01(0.28f, 0.85f, out.lateralEnclosure) *
        detail::smoothstep01(0.20f, 0.82f, out.ceilingCoverage);

    // Tunnel coupling: tight lateral walls + overhead ceiling sustain strong axial/cross
    // reflections even though the two ends along the tunnel axis are open.
    const float tunnelStrength = isRoofedTunnel
        ? detail::smoothstep01(0.24f, 0.65f, pairRatio) *
          detail::smoothstep01(0.40f, 0.85f, out.ceilingCoverage) *
          (1.0f - detail::smoothstep01(7.0f, 14.0f, out.minLateralSpan))
        : 0.0f;

    // Distant sheer hard cliff & opposing canyon cliff detection for outdoor echo.
    // Every outdoor echo reflector MUST pass sheerCliff + cliffRim (>= 8 m tall, grounded,
    // >= 4 blocks solid rock backing, laterally continuous) so trees, leaves, rolling
    // hills, and house exteriors under open sky NEVER trigger echo.
    float primaryEchoDist = 0.0f;
    float secondaryEchoDist = 0.0f;
    float primaryCavernDist = 0.0f;
    float secondaryCavernDist = 0.0f;
    std::uint8_t distantHardSectors = 0;
    std::uint8_t opposingEchoAxes = 0;

    const auto hasNearCliffRim = [&](std::size_t wallSector) noexcept -> bool {
        const double frac = (static_cast<double>(wallSector) *
                             static_cast<double>(horizonRays)) /
                            static_cast<double>(horizontalRays);
        const auto hA = static_cast<std::size_t>(std::floor(frac)) %
                        horizonRays;
        const auto hB = (hA + horizonRays - 1) %
                        horizonRays;
        return cliffRimMask[hA] || cliffRimMask[hB];
    };

    for (std::size_t i = 0; i < horizontalRays; ++i) {
        if (!out.wallHitMask[i]) continue;
        const float d = out.wallDistances[i];
        const float refl = out.wallReflectivity[i];
        const float alpha = detail::absorptionFromReflectivity(refl);
        if (d >= 10.0f && alpha <= 0.42f && out.ceilingCoverage >= 0.48f) {
            if (d > primaryCavernDist) {
                secondaryCavernDist = primaryCavernDist;
                primaryCavernDist = d;
            } else if (d > secondaryCavernDist) {
                secondaryCavernDist = d;
            }
        }
        if (out.cliffHitMask[i] && hasNearCliffRim(i) && d >= 15.0f && alpha <= 0.35f) {
            ++distantHardSectors;
            if (d > primaryEchoDist) {
                secondaryEchoDist = primaryEchoDist;
                primaryEchoDist = d;
            } else if (d > secondaryEchoDist) {
                secondaryEchoDist = d;
            }
        }
    }
    for (std::size_t axis = 0; axis < horizontalAxes; ++axis) {
        const std::size_t opp = axis + horizontalAxes;
        if (out.cliffHitMask[axis] && out.cliffHitMask[opp]) {
            const float span = out.wallDistances[axis] + out.wallDistances[opp];
            const float a0 = detail::absorptionFromReflectivity(out.wallReflectivity[axis]);
            const float a1 = detail::absorptionFromReflectivity(out.wallReflectivity[opp]);
            const bool rim = hasNearCliffRim(axis) || hasNearCliffRim(opp);
            if (span >= 18.0f && a0 <= 0.36f && a1 <= 0.36f && rim) {
                ++opposingEchoAxes;
            }
        }
    }

    // Unresolved rays represent a lower bound or an opening, not a confirmed
    // reflecting end wall. Keep the raw span for classification and diagnostics,
    // but do not use the range-limit placeholder as a measured acoustic length.
    const float acousticCorridorLength = out.corridorLengthFullyResolved
        ? out.corridorLength
        : std::max(out.confirmedCorridorSpan, std::max(12.0f, out.minLateralSpan * 4.0f));

    // Characteristic physical room dimensions and aperture-weighted Sabine decay.
    float spanX = 0.0f;
    float spanZ = 0.0f;
    float spanY = 0.0f;
    if (out.opposingWallPairs > 0) {
        spanX = out.minLateralSpan;
        spanZ = isRoofedTunnel
            ? std::min(acousticCorridorLength, std::max(out.minLateralSpan * 4.5f, 24.0f))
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
                // A bore is not a box, and plain Sabine under-reports it badly.
                //
                // Over a tube, Sabine converges to 0.161 * crossSection / (perimeter * alpha),
                // so it saturates: lengthening a tunnel stops lengthening the tail, when in
                // reality a longer tube is a longer way for a wavefront to travel before it
                // returns. The axial returns are not diffuse - they are a discrete train
                // arriving every round-trip length and decaying as the perimeter loses
                // energy - and that train is what you hear in a corridor.
                //
                // Modelled as log growth rather than linear: the first tens of metres dominate
                // (a 12 m tunnel is already audibly a corridor), and it is damped by the
                // perimeter loss so deep rock still rings harder than dirt. Measured against a
                // 1x2x121 bore this lifts T60 from 0.13 s to 0.67 s in stone and from
                // 0.09 s to 0.38 s in dirt, which is the difference between "wet but no
                // reverb return" and an actual tail.
                const float perimeterLoss = std::clamp(1.0f - out.meanAbsorption, 0.08f, 0.98f);
                const float axialGrowth =
                    0.55f * std::log2(1.0f + std::max(0.0f, acousticCorridorLength) / 12.0f);
                const float openMultiplier =
                    std::clamp(1.0f + axialGrowth * (0.35f + 0.65f * perimeterLoss), 1.0f, 2.60f);
                effectiveAlpha = std::clamp(
                    ((1.0f - tunnelOpen) * out.meanAbsorption + tunnelOpen) / openMultiplier,
                    0.03f, 1.0f);
                out.effectiveAbsorption = effectiveAlpha;
            }
            // When enclosed by deep solid underground rock mass (>= 4 blocks thick)
            // under a roofed cavity and using platform default reflectivity (where exact
            // block material IDs are unavailable), scale boundary absorption toward real
            // monolithic stone/deepslate so huge natural caverns reach their full physical
            // multi-second Sabine T60 (up to 30 s) while thin 1-block houses stay cozy.
            if (!isRoofedTunnel && out.wallHits > 0 && cavityStrength >= 0.45f &&
                out.meanReflectivity >= 0.65f && out.meanReflectivity <= 1.00f) {
                const float deepRockFrac =
                    static_cast<float>(deepRockWalls) / static_cast<float>(out.wallHits);
                if (deepRockFrac >= 0.55f) {
                    const float rockScale =
                        1.0f - 0.64f * deepRockFrac * cavityStrength;
                    const float rockAlpha =
                        std::clamp(out.meanAbsorption * rockScale, 0.062f, out.meanAbsorption);
                    effectiveAlpha = std::clamp(
                        solidBoundaryFraction * rockAlpha + out.openApertureFraction * 1.0f,
                        0.03f, 1.0f);
                    out.effectiveAbsorption = effectiveAlpha;
                }
            }
            float t60 = 0.161f * volume / (area * std::clamp(effectiveAlpha, 0.03f, 0.99f));
            if (out.listenerUnderwater) t60 = std::min(t60, 0.35f);
            out.sabineDecaySeconds = std::clamp(t60, 0.0f, kMaxReverbDecaySeconds);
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

    // Continuous echo authority (strictly gated, gentle musical feedback):
    //   * Large roofed caves / caverns: subtle spacious distant reflection beneath reverb.
    //   * True deep sheer-walled canyons / ravines (>= 8 m solid backed rock): clean bounce.
    //   * Wide tall underground gallery tunnels (never 1x2 strip mines or 1x1 pits).
    //   * Tall sheer mountain cliffs (>= 16 m, >= 8 m tall solid rock): single soft slapback.
    //   * Forests, under trees, sky-open hills, villages, porches, houses, small rooms,
    //     1x1 shafts, and narrow strip mines: STRICT ZERO echo.
    float echoAuth = 0.0f;
    float echoDist = 0.0f;
    float echoSpreadDist = 0.0f;
    float echoFb = 0.0f;

    // Echo pair gate: a hard pairRatio >= 0.58 cut rejected a fifth of fully
    // enclosed positions in the user's reported world. At the device's 12-axis
    // budget (rayCount floor 90) the reported mega-caverns resolve only 3-6 of
    // 12 opposing pairs (ratio 0.25-0.50) because irregular walls and tunnel
    // mouths drop a few axes, so those caverns got zero echo; rooms sitting on
    // the cut flapped audible on/off over a 2 m walk (6 pairs off -> 7 on). The
    // reverb path already ramps pairRatio smoothly (0.24..0.65); echo now ramps
    // from 0.08..0.62: at most 2 of 12 pairs (ratio <= 0.17) stays under the
    // 0.06 floor in a hard mega-cavern (strip mines/shafts additionally fail
    // minLateralSpan >= 11), while the reported 3-5 pair span-40 m caverns clear
    // it and borderline rooms change strength continuously instead of flipping.
    const float echoPairFactor = detail::smoothstep01(0.08f, 0.62f, pairRatio);
    const bool largeEnclosed =
        cavityStrength >= 0.45f &&
        out.ceilingCoverage >= 0.52f &&
        echoPairFactor > 0.0f &&
        out.minLateralSpan >= 11.0f &&
        (out.meanLateralSpan >= 18.0f || out.meanWallDistance >= 11.5f ||
         out.meanCeilingHeight >= 15.0f);

    if (largeEnclosed && surfaceHardness >= 0.48f) {
        const float maxDim = std::max({out.meanWallDistance, 0.5f * out.meanLateralSpan,
                                       0.75f * out.meanCeilingHeight});
        // Echo onset used to need an ~18-20 m room: the 9..38 ramp put auth at 0.015
        // in the user's 17.8 m room (zeroed by the 0.06 floor) while the 20.7 m room
        // beside it echoed - audible on/off walking between similar rooms. The room is
        // still gated by minLateralSpan >= 11 m, echoPairFactor > 0 and hardness >= 0.48,
        // so 7x7 test rooms and houses stay excluded; only the distance ramp moved
        // (2..48) so ~11-16 m maxDim clears the floor while giant spaces keep roughly
        // their old strength (send still capped at 0.27).
        const float sizeFactor = detail::smoothstep01(2.0f, 48.0f, maxDim);
        const float hardFactor = detail::smoothstep01(0.45f, 0.90f, surfaceHardness);
        echoAuth = std::clamp(sizeFactor * hardFactor * (0.45f + 0.55f * cavityStrength) *
                                  echoPairFactor,
                              0.0f, 0.85f);
        echoDist = maxDim;
        echoSpreadDist = secondaryCavernDist > 0.0f ? secondaryCavernDist : 0.78f * maxDim;
        echoFb = std::clamp(0.14f + 0.14f * sizeFactor * hardFactor, 0.12f, 0.28f);
    }

    if (out.ceilingCoverage < 0.44f && opposingEchoAxes >= 2 && canyonStrength >= 0.28f &&
        out.minCliffSpan >= 10.0f && surfaceHardness >= 0.52f) {
        const float halfSpan = std::max(0.5f * out.meanCliffSpan, primaryEchoDist * 0.75f);
        const float distFactor = detail::smoothstep01(6.0f, 22.0f, halfSpan);
        const float hardFactor = detail::smoothstep01(0.48f, 0.92f, surfaceHardness);
        const float echoAxisRatio =
            static_cast<float>(opposingEchoAxes) /
            static_cast<float>(horizontalAxes);
        const float axesFactor = std::clamp(echoAxisRatio / 0.50f, 0.45f, 1.0f);
        const float canyonEcho = std::clamp(
            0.85f * distFactor * hardFactor * axesFactor * (0.55f + 0.45f * canyonStrength),
            0.0f, 0.75f);
        if (canyonEcho > echoAuth) {
            echoAuth = canyonEcho;
            echoDist = std::max(halfSpan, primaryEchoDist * 0.85f);
            echoSpreadDist = secondaryEchoDist > 0.0f ? secondaryEchoDist : 0.74f * echoDist;
            echoFb = std::clamp(0.15f + 0.10f * axesFactor * hardFactor, 0.14f, 0.25f);
        }
    }

    // Only wide, tall underground galleries/mineshaft halls produce axial echo; tight
    // 1x2 strip mines and 1x1 shafts keep crisp close-walled reverb with zero echo.
    if (isRoofedTunnel && out.minLateralSpan >= 6.0f && out.verticalSpan >= 4.5f &&
        out.corridorLength >= 40.0f && surfaceHardness >= 0.58f) {
        const float lenFactor = detail::smoothstep01(34.0f, 80.0f, out.corridorLength);
        const float hardFactor = detail::smoothstep01(0.55f, 0.92f, surfaceHardness);
        const float tunnelEcho = std::clamp(0.38f * lenFactor * hardFactor, 0.0f, 0.42f);
        if (tunnelEcho > echoAuth) {
            echoAuth = tunnelEcho;
            echoDist = std::clamp(0.35f * out.corridorLength, 11.0f, 35.0f);
            echoSpreadDist = std::max(out.minLateralSpan, 0.65f * echoDist);
            echoFb = std::clamp(0.11f + 0.09f * hardFactor, 0.10f, 0.20f);
        }
    }

    const float cliffSectorFrac =
        static_cast<float>(distantHardSectors) /
        static_cast<float>(horizontalRays);
    if (echoAuth < 0.10f && out.ceilingCoverage < 0.25f && distantHardSectors >= 5 &&
        primaryEchoDist >= 16.0f && surfaceHardness >= 0.55f) {
        // Sheer tall mountain cliff face (a sufficient fraction of sectors of >= 9 m
        // solid backed hard rock at 16..96 m): single soft slapback, zero indoor reverb.
        const float distAtten = 1.0f - detail::smoothstep01(58.0f, hRange, primaryEchoDist);
        const float rise = detail::smoothstep01(14.0f, 23.0f, primaryEchoDist);
        const float hardFactor = detail::smoothstep01(0.52f, 0.92f, surfaceHardness);
        const float sectorFactor =
            std::clamp((cliffSectorFrac - 0.12f) / 0.38f, 0.42f, 0.85f);
        const float cliffEcho =
            std::clamp(0.58f * rise * (0.40f + 0.60f * distAtten) * hardFactor * sectorFactor,
                       0.0f, 0.45f);
        if (cliffEcho >= 0.10f) {
            echoAuth = cliffEcho;
            echoDist = primaryEchoDist;
            echoSpreadDist = secondaryEchoDist > 0.0f ? secondaryEchoDist : primaryEchoDist;
            echoFb = std::clamp(0.07f + 0.06f * sectorFactor, 0.07f, 0.13f);
        }
    }

    if (out.listenerUnderwater || echoAuth < 0.06f) {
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
    } else if (out.opposingWallPairs > 0 &&
               (cavityStrength >= 0.28f ||
                (out.ceilingCoverage >= 0.44f && out.lateralEnclosure >= 0.40f))) {
        // A room needs at least one opposing wall pair. Roofed-but-half-open spots
        // (log: w=5-9/24, pairs=0, span=0) used to qualify on roof+enclosure alone and
        // got full room treatment - wet up to 0.47 with 2-5.6 s tails in places the
        // listener can see straight out of. They now fall through to Shelter, which
        // caps wet at 0.28 and decay at 0.55 s. The gate is pairs == 0, not >= 2:
        // a jagged cave with pillars measures pairs=1 at some walk steps and must keep
        // room treatment (directional test walk). Real rooms measure pairs 7-12.
        out.spaceKind = AcousticSpaceKind::EnclosedRoom;
    } else if (canyonStrength >= 0.22f && out.ceilingCoverage < 0.44f) {
        out.spaceKind = AcousticSpaceKind::Canyon;
    } else if (shelterStrength >= 0.18f &&
               (out.lateralEnclosure < 0.40f || out.opposingWallPairs == 0)) {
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
