// RT Audio (Beta) must measure 4V/S by walking diffuse chords, not by assuming a cube.
//
// USER REPORT: "when I'm in a small gap in a big cave ... I think they forgot the measure,
// we're actually in a big cave but in the small gap that has a hole in the cave ground."
//
// That is a real bug, and a large one. The older estimator reports the mean distance to the
// first surface a ray happens to hit, then treats that as the side of a cube. Standing in a
// pit dug into a cave floor puts the listener close to five surfaces, so the reading
// collapsed to the pit's own size and the whole cave overhead was ignored:
//
//   cave 40x20x40 + 4x4x5 pit    true V/S = 4.938  ->  true 4V/S = 19.75 m
//   measured (old, local)                                 3.15 m   (-84%)
//   decay shipped value for that spot                     2.99 s   (true ~17.3 s)
//
// Adding that pit changes the true V/S by 1.2%, so the answer must barely move. The fix is
// the estimator Sabine already assumes: the mean chord length of a diffuse field equals
// 4V/S. A ray that climbs out of the pit and crosses the cave contributes one long chord,
// so proximity to a wall can no longer cap the result.
//
// WHAT THIS TEST PINS
//   1. the pit is read as part of the cave, not as a small room;
//   2. adding the pit does not change the answer much (the true V/S hardly changes);
//   3. ordinary spaces are not broken, and are in fact closer to analytic Sabine;
//   4. RT Audio defaults OFF, so the shipped mix is untouched.
//
// NOT asserted, deliberately: that decay grows with tunnel length. Real Sabine says it does
// not (V and S both grow linearly), and this work is a realism correction, not a loudness
// increase. See docs and commit history for the measurements behind that.
#include "spr/RoomAcousticController.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using sprbedrock::spr::BlockPos;
using sprbedrock::spr::RayHit;
using sprbedrock::spr::Vec3;

int failures = 0;
void expect(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "[chord-geom] FAIL: %s\n", what.c_str());
        ++failures;
    }
}

// A box interior, optionally with a pit carved out of the floor (open at its top).
struct Scene {
    std::string name;
    int x0 = 0, y0 = 0, z0 = 0, x1 = 0, y1 = 0, z1 = 0;
    bool hasPit = false;
    int px0 = 0, px1 = 0, py0 = 0, py1 = 0, pz0 = 0, pz1 = 0;
    Vec3 listener{0, 0, 0};
    double trueVolume = 0.0;
    double trueArea = 0.0;

    double trueMfp() const { return 4.0 * trueVolume / trueArea; }

    bool isAir(BlockPos b) const noexcept {
        if (b.x >= x0 && b.x <= x1 && b.y >= y0 && b.y <= y1 && b.z >= z0 && b.z <= z1) return true;
        return hasPit && b.x >= px0 && b.x <= px1 && b.y >= py0 && b.y <= py1 && b.z >= pz0 &&
               b.z <= pz1;
    }
};

class World final : public sprbedrock::spr::IBlockWorld {
public:
    explicit World(Scene s) noexcept : s_(std::move(s)) {}
    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        const Vec3 delta = to - from;
        const double length = delta.length();
        if (length <= 0.0) return {};
        const Vec3 dir = delta * (1.0 / length);
        const int steps = static_cast<int>(length / 0.02);
        for (int i = 1; i <= steps; ++i) {
            const Vec3 p = from + dir * (static_cast<double>(i) * 0.02);
            const BlockPos b{static_cast<int>(std::floor(p.x)),
                             static_cast<int>(std::floor(p.y)),
                             static_cast<int>(std::floor(p.z))};
            if (ignore && b.x == ignore->x && b.y == ignore->y && b.z == ignore->z) continue;
            if (s_.isAir(b)) continue;
            RayHit h;
            h.hit = true;
            h.block = b;
            h.point = p;
            h.normal = nrm(p, b, dir);
            return h;
        }
        return {};
    }
    float occlusion(BlockPos) const noexcept override { return 1.0f; }
    float reflectivity(BlockPos) const noexcept override { return 1.5f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }

private:
    static Vec3 nrm(Vec3 p, BlockPos b, Vec3 d) noexcept {
        const double fx = p.x - b.x, fy = p.y - b.y, fz = p.z - b.z;
        const double dx = std::min(fx, 1 - fx), dy = std::min(fy, 1 - fy), dz = std::min(fz, 1 - fz);
        if (dx <= dy && dx <= dz) return Vec3{d.x > 0 ? -1.0 : 1.0, 0.0, 0.0};
        if (dy <= dz) return Vec3{0.0, d.y > 0 ? -1.0 : 1.0, 0.0};
        return Vec3{0.0, 0.0, d.z > 0 ? -1.0 : 1.0};
    }
    Scene s_;
};

Scene boxScene(const char* name, int sx, int sy, int sz) {
    Scene s;
    s.name = name;
    s.x0 = 0; s.y0 = 0; s.z0 = 0;
    s.x1 = sx - 1; s.y1 = sy - 1; s.z1 = sz - 1;
    s.listener = Vec3{sx / 2.0, sy / 2.0, sz / 2.0};
    s.trueVolume = static_cast<double>(sx) * sy * sz;
    s.trueArea = 2.0 * (static_cast<double>(sx) * sy + static_cast<double>(sy) * sz +
                        static_cast<double>(sx) * sz);
    return s;
}

Scene floorCave() {
    Scene s;
    s.name = "cave floor";
    s.x0 = 0; s.y0 = 0; s.z0 = 0;
    s.x1 = 39; s.y1 = 19; s.z1 = 39;
    s.listener = Vec3{19.5, 0.5, 19.5};
    s.trueVolume = 40.0 * 20 * 40;
    s.trueArea = 2.0 * (40.0 * 20 + 20.0 * 40 + 40.0 * 40);
    return s;
}

Scene pitCave() {
    Scene s = floorCave();
    s.name = "pit in cave floor";
    s.hasPit = true;
    s.px0 = 18; s.px1 = 21; s.py0 = -5; s.py1 = -1; s.pz0 = 18; s.pz1 = 21;
    s.listener = Vec3{19.5, -4.5, 19.5};
    s.trueVolume = 40.0 * 20 * 40 + 4.0 * 4 * 5;
    s.trueArea = 2.0 * (40.0 * 20 + 20.0 * 40 + 40.0 * 40) +
                 (2.0 * (4.0 * 4 + 4.0 * 5 + 5.0 * 4) - 16.0);
    return s;
}

struct Measured {
    float decay = 0.0f;
    float mfp = 0.0f;
    bool valid = false;
};

// Two ticks, matching the 500 ms loop, so the walk has something to average.
Measured measureRtAudio(const Scene& scene) {
    World world(scene);
    sprbedrock::spr::RoomAcousticController controller;
    controller.setUseMeasuredRoomGeometry(true);
    controller.evaluateNow(world, scene.listener);
    const auto snap = controller.evaluateNow(world, scene.listener);
    return Measured{snap.decaySeconds, controller.measuredMeanFreePath(), snap.valid};
}

float measureShipped(const Scene& scene) {
    World world(scene);
    sprbedrock::spr::RoomAcousticController controller;  // RT Audio off
    return controller.evaluateNow(world, scene.listener).decaySeconds;
}

}  // namespace

int main() {
    const Scene pit = pitCave();
    const Scene flat = floorCave();

    const Measured pitMeasured = measureRtAudio(pit);
    const Measured flatMeasured = measureRtAudio(flat);
    const float shippedPit = measureShipped(pit);

    std::printf("[chord-geom] pit in cave:  RT Audio mfp %.2f m (true %.2f), decay %.2f s "
                "(true %.2f s)\n",
                static_cast<double>(pitMeasured.mfp), pit.trueMfp(),
                static_cast<double>(pitMeasured.decay), 0.161 * (pit.trueMfp() / 4.0) / 0.046);
    std::printf("[chord-geom] open cave:    RT Audio mfp %.2f m (true %.2f), decay %.2f s\n",
                static_cast<double>(flatMeasured.mfp), flat.trueMfp(),
                static_cast<double>(flatMeasured.decay));
    std::printf("[chord-geom] pit, old estimator (RT Audio off): decay %.2f s\n",
                static_cast<double>(shippedPit));

    // --- 1. The pit is part of the cave, not a small room. ---------------------------
    //
    // The old estimator gave ~3.0 s here. The pit's own box would be 4x4x5 -> V/S = 1.43 ->
    // ~1.2 s, so a reading near either of those means the cave was ignored. Require the
    // measured free path to be most of the way to the true 19.75 m.
    expect(pitMeasured.valid, "the pit must produce a valid room measurement");
    expect(pitMeasured.mfp > 12.0f,
           "the pit must be read as part of the cave: mean free path should be near the true "
           "19.75 m, not the pit's own ~1.4 m");
    expect(pitMeasured.decay > 8.0f,
           "decay inside the pit must reflect the cave (true ~17 s), not a small room");

    // --- 2. Adding the pit must barely change the answer. ----------------------------
    //
    // True V/S moves 1.2% between these two scenes. The old estimator moved by a factor of
    // 4.2, which is what the user was hearing.
    expect(flatMeasured.mfp > 12.0f, "the open cave floor must still read as a big space");
    const float ratio = flatMeasured.mfp > 0.0f ? pitMeasured.mfp / flatMeasured.mfp : 0.0f;
    expect(ratio > 0.70f && ratio < 1.30f,
           "a 4x4x5 pit in a 40x20x40 cave changes true V/S by 1.2%, so the measured free "
           "path must stay within about 30% of the flat-floor reading");

    // --- 3. Ordinary spaces must not regress. ---------------------------------------
    struct Case {
        const char* name;
        Scene scene;
    };
    const std::vector<Case> ordinary{
        {"3x3x3 closet", boxScene("closet", 3, 3, 3)},
        {"7x4x9 room", boxScene("room", 7, 4, 9)},
        {"16x6x16 hall", boxScene("hall", 16, 6, 16)},
        {"3x3x40 tunnel", boxScene("tunnel", 3, 3, 40)},
        {"40x20x40 cave", boxScene("cave", 40, 20, 40)},
    };

    constexpr double kAlpha = 0.046;  // measured stone absorption
    for (const auto& c : ordinary) {
        const Measured m = measureRtAudio(c.scene);
        const double trueDecay = 0.161 * (c.scene.trueMfp() / 4.0) / kAlpha;
        const double err = std::abs(static_cast<double>(m.decay) - trueDecay) / trueDecay;
        std::printf("[chord-geom] %-14s mfp %6.2f (true %6.2f)  decay %6.2f (true %6.2f)  "
                    "err %+4.0f%%\n",
                    c.name, static_cast<double>(m.mfp), c.scene.trueMfp(),
                    static_cast<double>(m.decay), trueDecay,
                    100.0 * (static_cast<double>(m.decay) - trueDecay) / trueDecay);
        expect(err < 0.20,
               std::string(c.name) + ": decay must stay within 20% of analytic Sabine "
                                     "(alpha = 0.046), got " + std::to_string(m.decay) + " s");
    }

    // --- 4. Default off: the shipped mix must not move. -----------------------------
    sprbedrock::spr::RoomAcousticController fresh;
    expect(!fresh.useMeasuredRoomGeometry(),
           "RT Audio measured geometry must default to OFF so the shipped mix is unchanged");
    expect(fresh.measuredMeanFreePath() == 0.0f,
           "no chord walk may run while RT Audio is off");

    if (failures == 0) {
        std::puts("[chord-geom] a pit in a cave floor is measured as part of the cave, "
                  "ordinary rooms stay within 20% of Sabine, and RT Audio is off by default.");
    }
    return failures == 0 ? 0 : 1;
}
