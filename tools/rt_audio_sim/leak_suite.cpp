// Where does occlusion leak when a source is sealed away from the listener?
//
// The user reports the leak twice: sound from a source that is walled off from the listener
// still gets through. The earlier fix (commit 6009fea) gated the REVERB BANDS on return
// visibility. This probe tests every channel the evaluator produces across wall
// thicknesses, a one-block hole, and a non-full (fence) wall, so the channel that still
// leaks is named rather than guessed at.
//
// Geometry: a sealed room (interior x 15..23, z 15..23, y 1..4) inside a larger hall
// (x 0..39, y 0..11, z 0..39). The room shell is `thickness` blocks on all sides plus a
// roof at y=5 and a floor at y=0. SOURCE sits at the room centre; LISTENER sits out in
// the hall on the -x axis, lined up with the hole when one is punched.
//
// Build:
//   g++ -std=c++20 -O2 -Iinclude -Isrc -o /tmp/leak_suite \
//       tools/rt_audio_sim/leak_suite.cpp src/spr/AcousticEvaluator.cpp
#include "spr/AcousticEvaluator.hpp"

#include <cmath>
#include <cstdio>
#include <string>

namespace {

using sprbedrock::spr::BlockPos;
using sprbedrock::spr::RayHit;
using sprbedrock::spr::Vec3;

struct Shape {
    int thickness = 1;
    bool hole = false;
    bool fence = false;

    bool isAir(BlockPos b) const noexcept {
        const bool hall = b.x >= 0 && b.x <= 39 && b.y >= 0 && b.y <= 11 && b.z >= 0 && b.z <= 39;
        if (!hall) return false;
        const int lo = 15 - thickness;
        const int hi = 23 + thickness;
        const bool inShell = b.x >= lo && b.x <= hi && b.z >= lo && b.z <= hi &&
                             b.y >= 0 && b.y <= 5;
        if (!inShell) return true;
        const bool interior = b.x >= 15 && b.x <= 23 && b.z >= 15 && b.z <= 23 &&
                              b.y >= 1 && b.y <= 4;
        if (interior) return true;
        // The hole is punched through every wall layer at y=2, z=19.
        if (hole && b.y == 2 && b.z == 19 && b.x >= lo && b.x <= hi) return true;
        return false;
    }
};

class World final : public sprbedrock::spr::IBlockWorld {
public:
    explicit World(Shape s) noexcept : s_(s) {}

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        const Vec3 delta = to - from;
        const double length = delta.length();
        if (length <= 0.0) return {};
        const Vec3 dir = delta * (1.0 / length);
        constexpr double kStep = 0.01;
        const int steps = static_cast<int>(length / kStep);
        BlockPos prev{static_cast<int>(std::floor(from.x)),
                      static_cast<int>(std::floor(from.y)),
                      static_cast<int>(std::floor(from.z))};
        for (int i = 1; i <= steps; ++i) {
            const Vec3 p = from + dir * (static_cast<double>(i) * kStep);
            const BlockPos b{static_cast<int>(std::floor(p.x)),
                             static_cast<int>(std::floor(p.y)),
                             static_cast<int>(std::floor(p.z))};
            if (ignore && b.x == ignore->x && b.y == ignore->y && b.z == ignore->z) {
                prev = b;
                continue;
            }
            if (s_.isAir(b)) {
                prev = b;
                continue;
            }
            // Exact entry-face normal: the axis along which the block index changed
            // between the last air sample and this solid one. (A distance-based guess
            // picks the wrong face at corners, which lets reflected rays tunnel through
            // the ignored starting block and fake a "shared airspace" return.)
            RayHit h;
            h.hit = true;
            h.block = b;
            h.point = p;
            if (b.x != prev.x) {
                h.normal = Vec3{dir.x > 0 ? -1.0 : 1.0, 0.0, 0.0};
            } else if (b.y != prev.y) {
                h.normal = Vec3{0.0, dir.y > 0 ? -1.0 : 1.0, 0.0};
            } else {
                h.normal = Vec3{0.0, 0.0, dir.z > 0 ? -1.0 : 1.0};
            }
            return h;
        }
        return {};
    }
    float occlusion(BlockPos) const noexcept override { return 1.0f; }
    float reflectivity(BlockPos) const noexcept override { return 1.5f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return !s_.fence; }
    bool water(BlockPos) const noexcept override { return false; }

private:
    Shape s_;
};

double db(double g) { return g > 0.0 ? 20.0 * std::log10(g) : -999.0; }

void run(const char* label, const Shape& shape, Vec3 source, Vec3 listener) {
    World world(shape);
    sprbedrock::spr::SoundPhysicsConfig config;
    config.environmentEvaluationRayCount = 32;
    config.environmentEvaluationRayBounces = 4;

    sprbedrock::spr::SoundInput input{};
    input.source = source;
    input.listener = listener;
    input.sourceMaxDistance = 64.0f;

    const auto r = sprbedrock::spr::AcousticEvaluator::evaluate(world, config, input);

    std::printf("%-34s occ=%5.2f  gain=%7.4f (%+6.1f dB)  cut=%7.4f  "
                "sends=%.3f %.3f %.3f %.3f  shared=%u\n",
                label, r.occlusion, static_cast<double>(r.directGain), db(r.directGain),
                static_cast<double>(r.directCutoff),
                static_cast<double>(r.sendGain[0]), static_cast<double>(r.sendGain[1]),
                static_cast<double>(r.sendGain[2]), static_cast<double>(r.sendGain[3]),
                r.sharedAirspaceCount);
}

}  // namespace

int main() {
    const Vec3 src{19.5, 2.5, 19.5};    // room centre
    const Vec3 out{5.5, 2.5, 19.5};     // hall, on the -x axis through the hole line
    const Vec3 inRoom{22.5, 2.5, 19.5}; // inside the room, same side as the source

    run("same room (control)", Shape{1, false, false}, src, inRoom);
    run("sealed, 1-block wall", Shape{1, false, false}, src, out);
    run("sealed, 2-block wall", Shape{2, false, false}, src, out);
    run("sealed, 3-block wall", Shape{3, false, false}, src, out);
    run("hole in 1-block wall", Shape{1, true, false}, src, out);
    run("hole in 2-block wall", Shape{2, true, false}, src, out);
    run("fence wall (non-full)", Shape{1, false, true}, src, out);
    run("listener sealed, src out", Shape{1, false, false}, out, src);

    std::puts("\nRead: gain is the dry-path level. A solid wall should cost tens of dB,");
    std::puts("a hole should cost noticeably less, and the control must stay at 0 dB.");
    return 0;
}
