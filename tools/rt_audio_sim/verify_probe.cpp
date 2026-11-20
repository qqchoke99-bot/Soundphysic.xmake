// Verification for RT Audio (Beta): measured V/S from diffuse chords.
//
// Prints, for every space that matters, the decay the shipped mix uses (RT Audio OFF) and
// the decay RT Audio selects, against the analytic Sabine value computed from hand-written
// V and S. The important columns:
//
//   * "shipped" must equal the numbers the mod produced before this change, because the
//     toggle is off by default and nothing about the default mix may move.
//   * "RT Audio" must be closer to "true" than "shipped" is, everywhere - not only in the
//     pit that prompted the work.
//
// Build:
//   g++ -std=c++20 -O2 -Iinclude -Isrc -o /tmp/verify_probe \
//       tools/rt_audio_sim/verify_probe.cpp src/spr/AcousticEvaluator.cpp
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

}  // namespace

int main() {
    std::vector<Scene> scenes;
    scenes.push_back(boxScene("3x3x3 closet", 3, 3, 3));
    scenes.push_back(boxScene("7x4x9 room", 7, 4, 9));
    scenes.push_back(boxScene("16x6x16 hall", 16, 6, 16));
    scenes.push_back(boxScene("3x3x40 tunnel", 3, 3, 40));
    scenes.push_back(boxScene("40x20x40 cave", 40, 20, 40));

    // Pit in a cave floor - the geometry that started this.
    {
        Scene s;
        s.name = "pit in cave floor";
        s.x0 = 0; s.y0 = 0; s.z0 = 0;
        s.x1 = 39; s.y1 = 19; s.z1 = 39;
        s.hasPit = true;
        s.px0 = 18; s.px1 = 21; s.py0 = -5; s.py1 = -1; s.pz0 = 18; s.pz1 = 21;
        s.listener = Vec3{19.5, -4.5, 19.5};
        // Cave walls, plus the pit's inner walls and floor, minus the 4x4 opening it took
        // out of the cave floor.
        s.trueVolume = 40.0 * 20 * 40 + 4.0 * 4 * 5;
        s.trueArea = 2.0 * (40.0 * 20 + 20.0 * 40 + 40.0 * 40) + (2.0 * (4.0 * 4 + 4.0 * 5 + 5.0 * 4) - 16.0);
        scenes.push_back(s);
    }

    std::printf("%-22s %8s %8s %8s   %8s %8s %8s   %s\n", "space", "mfp old", "mfp RT", "mfp true",
                "T60 ship", "T60 RT", "T60 true", "verdict");

    int improved = 0, worsened = 0;
    for (const auto& scene : scenes) {
        World world(scene);

        sprbedrock::spr::RoomAcousticController shipped;  // RT Audio off
        const float shippedDecay = shipped.evaluateNow(world, scene.listener).decaySeconds;

        sprbedrock::spr::RoomAcousticController rtAudio;  // RT Audio on
        rtAudio.setUseMeasuredRoomGeometry(true);
        // evaluateNow is one tick; accumulate the way the 500 ms loop does so the numbers
        // here match what a player who paused for a moment would get.
        rtAudio.evaluateNow(world, scene.listener);
        const float rtDecay = rtAudio.evaluateNow(world, scene.listener).decaySeconds;
        const float rtMfp = rtAudio.measuredMeanFreePath();

        // alpha = 0.046 is the stone absorption these walls report.
        constexpr double kAlpha = 0.046;
        const double trueDecay = 0.161 * (scene.trueMfp() / 4.0) / kAlpha;

        const bool better = std::abs(rtDecay - trueDecay) < std::abs(shippedDecay - trueDecay);
        if (better) ++improved; else ++worsened;

        std::printf("%-22s %8s %8.2f %8.2f   %8.2f %8.2f %8.2f   %s\n", scene.name.c_str(), "-",
                    static_cast<double>(rtMfp), scene.trueMfp(),
                    static_cast<double>(shippedDecay), static_cast<double>(rtDecay), trueDecay,
                    better ? "better" : "WORSE");
    }

    std::printf("\n%d improved, %d worsened\n", improved, worsened);
    std::printf("(alpha = 0.046 stone absorption; true T60 = 0.161 * V/S / alpha)\n");
    return worsened == 0 ? 0 : 1;
}
