// Proves the environment raycast against a mock world.
//
// This is the og-SPR measurement path: fan of rays out from the listener, mean wall
// distance and mean material, reduced to a physical probe, turned into Sabine decay.
//
// It is tested against a mock world on purpose. The device blocker is the world
// QUERY (the engine's solid-block signature does not resolve), not the raycast logic.
// Keeping this pure means the physics is proven now and switches on the instant any
// IBlockWorld implementation works - and a regression here can never be confused with
// "the signature still did not resolve".

#include <cmath>
#include <cstdio>
#include <vector>

#include "spr/EnvironmentRaycaster.hpp"

using namespace sprbedrock::spr;

namespace {

int failures = 0;

void expect(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "[raycast] FAILED: %s\n", what);
        ++failures;
    }
}

// A hollow axis-aligned box of solid blocks. Air inside, walls of a given material.
class BoxWorld final : public IBlockWorld {
public:
    BoxWorld(double halfExtent, float reflectivity, bool withCeiling)
        : half_(halfExtent), reflectivity_(reflectivity), ceiling_(withCeiling) {}

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        // Step finely enough for a test; this is a reference implementation, not the
        // device path.
        const Vec3 d = to - from;
        const double length = d.length();
        if (!(length > 0.0)) return makeMiss(to);
        const int steps = static_cast<int>(length * 16.0) + 1;
        for (int i = 1; i <= steps; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(steps);
            const Vec3 p = from + d * t;
            const BlockPos cell{static_cast<std::int32_t>(std::floor(p.x)),
                                static_cast<std::int32_t>(std::floor(p.y)),
                                static_cast<std::int32_t>(std::floor(p.z))};
            if (ignore && cell.x == ignore->x && cell.y == ignore->y && cell.z == ignore->z)
                continue;
            if (!inside(p)) continue;
            RayHit hit;
            hit.hit = true;
            hit.point = p;
            hit.block = cell;
            const Vec3 lo = p - from;
            const double ax = std::abs(lo.x), ay = std::abs(lo.y), az = std::abs(lo.z);
            hit.normal = ax >= ay && ax >= az ? Vec3{lo.x > 0 ? -1.0 : 1.0, 0, 0}
                          : ay >= az           ? Vec3{0, lo.y > 0 ? -1.0 : 1.0, 0}
                                               : Vec3{0, 0, lo.z > 0 ? -1.0 : 1.0};
            return hit;
        }
        return makeMiss(to);
    }

    float occlusion(BlockPos) const noexcept override { return 1.0f; }
    float reflectivity(BlockPos) const noexcept override { return reflectivity_; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }

private:
    // Solid = the shell of a box x,z in [-half, half], y in [0, height].
    // The walls are FINITE: above the wall top there is nothing, so an upward ray
    // escapes rather than eventually clipping a wall 35 m overhead. That distinction
    // is exactly what enclosure is meant to capture.
    bool inside(Vec3 p) const noexcept {
        constexpr double kHeight = 4.0;
        const bool belowFloor = p.y < 0.0;
        const bool aboveWalls = p.y > kHeight;
        if (aboveWalls) return ceiling_;      // only a roof blocks upward rays
        if (belowFloor) return true;          // the floor always blocks
        const bool outsideX = std::abs(p.x) > half_;
        const bool outsideZ = std::abs(p.z) > half_;
        return outsideX || outsideZ;
    }
    static RayHit makeMiss(Vec3 to) noexcept {
        RayHit miss;
        miss.point = to;
        return miss;
    }
    double half_;
    float reflectivity_;
    bool ceiling_;
};

// A world that reports nothing solid. This is what a broken or unavailable world
// query looks like from the raycast's point of view, and it must produce no room.
class EmptyWorld final : public IBlockWorld {
public:
    RayHit raycast(Vec3 to, Vec3, const BlockPos*) const noexcept override {
        RayHit miss;
        miss.point = to;
        return miss;
    }
    float occlusion(BlockPos) const noexcept override { return 0.0f; }
    float reflectivity(BlockPos) const noexcept override { return 0.0f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return false; }
    bool water(BlockPos) const noexcept override { return false; }
};

}  // namespace

int main() {
    const Vec3 listener{0.5, 2.5, 0.5};

    // 1. Enclosed room with a ceiling: every ray should hit something, and the mean
    //    wall distance should be close to the room's true half-extent.
    BoxWorld room(4.0, 1.5f, true);
    RaycastSettings settings;
    expect(settings.rayCount == 32, "default environment probe uses 32 rays");
    expect(settings.maxDistance >= 96.0f,
           "world probe reaches 96 m before declaring a ray escaped");
    const auto highMeasure = measureEnvironment(room, listener, RaycastSettings{100});
    expect(highMeasure.raysCast == 100, "high quality environment probe uses 100 rays");
    settings.rayCount = 32;
    settings.maxDistance = 48.0f;
    const auto roomMeasure = measureEnvironment(room, listener, settings);

    std::printf("[raycast] room: hits=%u/%u meanDist=%.2f refl=%.2f enclosure=%.2f decay=%.2fs\n",
                roomMeasure.raysHit, roomMeasure.raysCast, roomMeasure.meanHitDistance,
                roomMeasure.meanReflectivity, roomMeasure.probe.enclosure,
                sabineDecaySeconds(roomMeasure.probe));

    expect(roomMeasure.probe.valid, "an enclosed room must produce a valid probe");
    expect(roomMeasure.raysHit == roomMeasure.raysCast,
           "a closed box must stop every ray");
    expect(roomMeasure.probe.enclosure > 0.99f, "a closed box is fully enclosed");
    // Rays stop at the wall surface; the mean distance from a corner-ish point is
    // between a few metres and the box diagonal. Loose bounds, clear intent.
    expect(roomMeasure.meanHitDistance > 1.0f && roomMeasure.meanHitDistance < 12.0f,
           "mean wall distance must be plausible for a 8x8x4 room");
    expect(sabineDecaySeconds(roomMeasure.probe) > 0.3f,
           "a hard enclosed room must have an audible tail");

    // 2. Same room, soft walls: shorter tail, same geometry.
    BoxWorld padded(4.0, 0.10f, true);
    const auto paddedMeasure = measureEnvironment(padded, listener, settings);
    std::printf("[raycast] padded: refl=%.2f decay=%.2fs\n", paddedMeasure.meanReflectivity,
                sabineDecaySeconds(paddedMeasure.probe));
    expect(sabineDecaySeconds(paddedMeasure.probe) < sabineDecaySeconds(roomMeasure.probe),
           "soft walls must decay faster than stone, at identical geometry");
    expect(paddedMeasure.raysHit == roomMeasure.raysHit,
           "material must not change how many rays are stopped");

    // 3. Same geometry without a ceiling = effectively outdoors upward. Enclosure must
    //    drop, and the tail must collapse. This is the case a naive Sabine gets wrong.
    BoxWorld openTop(4.0, 1.5f, false);
    const auto openMeasure = measureEnvironment(openTop, listener, settings);
    std::printf("[raycast] openTop: hits=%u/%u enclosure=%.2f openSky=%.2f decay=%.2fs\n",
                openMeasure.raysHit, openMeasure.raysCast, openMeasure.probe.enclosure,
                openMeasure.probe.openSky, sabineDecaySeconds(openMeasure.probe));
    expect(openMeasure.probe.enclosure < roomMeasure.probe.enclosure,
           "removing the ceiling must reduce enclosure");
    expect(openMeasure.probe.openSky > roomMeasure.probe.openSky,
           "removing the ceiling must increase upward-ray sky visibility");
    expect(sabineDecaySeconds(openMeasure.probe) < sabineDecaySeconds(roomMeasure.probe),
           "an open-topped space must ring less than a sealed one");

    // 4. Nothing at all: no world, no room, no reverb. Never a default.
    EmptyWorld nowhere;
    const auto empty = measureEnvironment(nowhere, listener, settings);
    expect(empty.raysHit == 0, "an empty world must stop no rays");
    expect(sabineDecaySeconds(empty.probe) == 0.0f,
           "an empty world must produce no tail, not a default one");

    // 5. Determinism: two identical measurements must agree exactly, otherwise a
    //    regression cannot be told from noise.
    const auto again = measureEnvironment(room, listener, settings);
    expect(again.meanHitDistance == roomMeasure.meanHitDistance,
           "measurement must be deterministic");

    // 6. Cost is bounded: the ray count is respected exactly.
    expect(roomMeasure.raysCast == settings.rayCount, "exactly rayCount rays are cast");

    if (failures == 0) std::printf("[raycast] environment measurement behaves\n");
    return failures == 0 ? 0 : 1;
}
