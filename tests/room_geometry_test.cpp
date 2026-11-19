// Does RT Audio (Beta) use measured room geometry, and is the default untouched?
//
// Sabine needs V/S. The shipped estimator derives it from a single scalar (`side`, the mean
// distance to a visible surface) and then ASSUMES A CUBE: V = side^3, S = 6*side^2. For a
// long corridor that is wrong in one direction:
//
//   3x3x40 tunnel   true V/S = 0.723   cube of side 5.63 gives 0.938  (+30%)
//
// RT Audio (Beta) additionally reports a decay computed from the real spans already
// measured by the directional probe (corridorLength x minLateralSpan x verticalSpan). This
// test pins three things:
//
//   1. a tunnel's measured V/S is meaningfully shorter than the cube assumption,
//   2. a genuinely cubic cavern is unaffected (the assumption is right there),
//   3. the DEFAULT snapshot value is unchanged, so the shipped mix does not move.
//
// NOTE what is deliberately NOT asserted: that decay grows with tunnel length. Real Sabine
// says it does not - doubling a tunnel moves V/S by ~1.6% because V and S both grow
// linearly - and this change is meant to be more realistic, not louder.
#include "spr/RoomAcousticController.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

namespace {

using sprbedrock::spr::BlockPos;
using sprbedrock::spr::RayHit;
using sprbedrock::spr::Vec3;

int failures = 0;
void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "[room-geom] FAIL: %s\n", what);
        ++failures;
    }
}

struct Dims {
    int x0, y0, z0, x1, y1, z1;
};

class BoxWorld final : public sprbedrock::spr::IBlockWorld {
public:
    explicit BoxWorld(Dims d) noexcept : d_(d) {}

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        const Vec3 delta = to - from;
        const double length = delta.length();
        if (length <= 0.0) return {};
        const Vec3 dir = delta * (1.0 / length);
        constexpr double kStep = 0.02;
        const int steps = static_cast<int>(length / kStep);
        for (int i = 1; i <= steps; ++i) {
            const Vec3 p = from + dir * (static_cast<double>(i) * kStep);
            const BlockPos b{static_cast<int>(std::floor(p.x)),
                             static_cast<int>(std::floor(p.y)),
                             static_cast<int>(std::floor(p.z))};
            if (ignore != nullptr && b.x == ignore->x && b.y == ignore->y && b.z == ignore->z)
                continue;
            if (isAir(b)) continue;
            RayHit hit;
            hit.hit = true;
            hit.block = b;
            hit.point = p;
            hit.normal = faceNormal(p, b, dir);
            return hit;
        }
        return {};
    }

    float occlusion(BlockPos) const noexcept override { return 1.0f; }
    float reflectivity(BlockPos) const noexcept override { return 1.5f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }

    bool isAir(BlockPos b) const noexcept {
        return b.x >= d_.x0 && b.x <= d_.x1 && b.y >= d_.y0 && b.y <= d_.y1 && b.z >= d_.z0 &&
               b.z <= d_.z1;
    }

    Vec3 centre() const noexcept {
        return Vec3{(d_.x0 + d_.x1 + 1) / 2.0, (d_.y0 + d_.y1 + 1) / 2.0,
                    (d_.z0 + d_.z1 + 1) / 2.0};
    }

private:
    static Vec3 faceNormal(Vec3 p, BlockPos b, Vec3 dir) noexcept {
        const double fx = p.x - b.x, fy = p.y - b.y, fz = p.z - b.z;
        const double dx = std::min(fx, 1.0 - fx);
        const double dy = std::min(fy, 1.0 - fy);
        const double dz = std::min(fz, 1.0 - fz);
        if (dx <= dy && dx <= dz) return Vec3{dir.x > 0 ? -1.0 : 1.0, 0.0, 0.0};
        if (dy <= dz) return Vec3{0.0, dir.y > 0 ? -1.0 : 1.0, 0.0};
        return Vec3{0.0, 0.0, dir.z > 0 ? -1.0 : 1.0};
    }

    Dims d_;
};

// Runs the real controller twice: once with the RT Audio geometry option off (shipped
// default) and once on.
struct Pair {
    float shippedDecay = 0.0f;
    float measuredDecay = 0.0f;
    bool valid = false;
};

Pair measureBoth(Dims d) {
    BoxWorld world(d);
    const Vec3 listener = world.centre();
    Pair out;

    sprbedrock::spr::RoomAcousticController off;
    sprbedrock::spr::RoomAcousticController on;
    on.setUseMeasuredRoomGeometry(true);

    const auto snapOff = off.evaluateNow(world, listener);
    const auto snapOn = on.evaluateNow(world, listener);
    out.shippedDecay = snapOff.decaySeconds;
    out.measuredDecay = snapOn.decaySeconds;
    out.valid = snapOff.valid && snapOn.valid;
    return out;
}

}  // namespace

int main() {
    // --- 1. A long corridor: the cube assumption over-predicts decay. -----------------
    const auto tunnel = measureBoth(Dims{0, 0, 0, 2, 2, 39});  // 3x3x40
    std::printf("[room-geom] 3x3x40 tunnel: shipped=%.2f s  RT Audio measured=%.2f s\n",
                static_cast<double>(tunnel.shippedDecay),
                static_cast<double>(tunnel.measuredDecay));
    expect(tunnel.valid, "the tunnel must produce a valid room measurement");
    expect(tunnel.measuredDecay < tunnel.shippedDecay * 0.95f,
           "RT Audio must shorten a long tunnel's decay: the cube assumption over-predicts "
           "V/S by ~30% for a corridor");

    // --- 2. A genuinely cubic cavern: the assumption is correct, so no big change. ----
    const auto cave = measureBoth(Dims{0, 0, 0, 29, 29, 29});  // 30x30x30
    std::printf("[room-geom] 30x30x30 cave:  shipped=%.2f s  RT Audio measured=%.2f s\n",
                static_cast<double>(cave.shippedDecay),
                static_cast<double>(cave.measuredDecay));
    expect(cave.valid, "the cave must produce a valid room measurement");
    const float caveDelta = std::abs(cave.measuredDecay - cave.shippedDecay);
    expect(caveDelta < cave.shippedDecay * 0.25f,
           "a roughly cubic cavern must barely change: the cube assumption is already right "
           "there, so a large swing would mean the spans are being misread");

    // --- 3. Defaults are untouched. --------------------------------------------------
    sprbedrock::spr::RoomAcousticController fresh;
    expect(!fresh.useMeasuredRoomGeometry(),
           "RT Audio geometry must default to OFF so the shipped mix is unchanged");

    if (failures == 0) {
        std::puts("[room-geom] RT Audio uses measured V/S (shortening long corridors), "
                  "leaves cubic spaces alone, and is off by default.");
    }
    return failures == 0 ? 0 : 1;
}
