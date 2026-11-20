// Does a long tunnel get the reverb and echo its size should give it?
//
// The user reports that a very long tunnel has less reverb and echo than it should. The
// room model reduces everything to a single scalar `side` = mean distance to a visible
// surface, then treats the space as a CUBE of that side (volume = side^3,
// surface = 6*side^2). For a 3x3 cross-section tunnel 40 blocks long, the mean distance to
// a wall is ~2 m, so the model sees an 8 m^3 box and never learns the tunnel is 40 blocks
// long. Whether that shows up in the output is the question this probe answers.
//
// Compares, all with a source and listener in the middle of the space:
//   3x3x40 long tunnel      (long in Z, cramped in X/Y)
//   40x40x40 big cave       (deep in every direction)
//   3x3x3 closet            (small in every direction)
//   20x3x3 wide hall        (long in X, cramped in Y/Z)
#include "spr/SppRoomMeasurement.hpp"

#include <cmath>
#include <cstdio>

namespace {

using sprbedrock::spr::BlockPos;
using sprbedrock::spr::RayHit;
using sprbedrock::spr::Vec3;

struct Dims {
    int x0, y0, z0;  // interior air min (inclusive)
    int x1, y1, z1;  // interior air max (inclusive)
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

void report(const char* label, Dims d) {
    const BoxWorld world(d);
    const Vec3 listener = world.centre();
    const auto base = sprbedrock::spr::measureEnvironment(
        world, listener, sprbedrock::spr::RaycastSettings{});
    // Pass the real directional analysis in: without it measureSppRoom has no spans and
    // falls back to the assumed cube, which is exactly the comparison being made here.
    const auto directional = sprbedrock::spr::measureDirectionalRoom(world, listener);
    const auto m = sprbedrock::spr::measureSppRoom(world, listener, base, &directional);

    // Same evaluator the runtime uses for the 4-band reverb + echo.
    sprbedrock::spr::SoundInput in;
    in.source = listener;
    in.listener = listener;
    in.sourceMaxDistance = 64.0f;
    in.ambient = true;
    auto cfg = sprbedrock::spr::SoundPhysicsConfig{};
    cfg.evaluateAmbientSounds = true;
    cfg.environmentEvaluationRayCount = 24;
    cfg.environmentEvaluationRayBounces = 2;
    const auto eval = sprbedrock::spr::AcousticEvaluator::evaluate(world, cfg, in);

    const double volume = static_cast<double>(d.x1 - d.x0 + 1) * (d.y1 - d.y0 + 1) *
                          (d.z1 - d.z0 + 1);
    std::printf("\n%-22s interior %2d x %2d x %2d  = %6.0f blocks^3\n", label,
                d.x1 - d.x0 + 1, d.y1 - d.y0 + 1, d.z1 - d.z0 + 1, volume);
    std::printf("  spans L=%.1f W=%.1f H=%.1f  meanDist=%5.2f m\n",
                static_cast<double>(directional.corridorLength),
                static_cast<double>(directional.minLateralSpan),
                static_cast<double>(directional.verticalSpan),
                static_cast<double>(m.meanVisibleDistance));
    std::printf("  decay: cube-assumed = %6.2f s   measured V/S = %6.2f s   (measured used: %s)\n",
                static_cast<double>(m.decaySeconds), static_cast<double>(m.decaySecondsMeasured),
                m.usedMeasuredGeometry ? "yes" : "no");
    std::printf("  sends  0=%.3f 1=%.3f 2=%.3f 3=%.3f   echoSend=%.3f echoDelay=%.3f\n",
                static_cast<double>(eval.sendGain[0]), static_cast<double>(eval.sendGain[1]),
                static_cast<double>(eval.sendGain[2]), static_cast<double>(eval.sendGain[3]),
                static_cast<double>(eval.echoSendGain),
                static_cast<double>(eval.echoDelay));
}

}  // namespace

int main() {
    std::printf("All spaces are stone, source and listener at the centre.\n");
    std::printf("Question: does a long tunnel behave like its volume, or like its "
                "cross-section?\n");

    report("3x3x40 tunnel", Dims{0, 0, 0, 2, 2, 39});
    report("3x3x80 tunnel", Dims{0, 0, 0, 2, 2, 79});
    report("20x3x3 hall", Dims{0, 0, 0, 19, 2, 2});
    report("40x40x40 cave", Dims{0, 0, 0, 39, 39, 39});
    report("3x3x3 closet", Dims{0, 0, 0, 2, 2, 2});

    std::printf("\nIf the two long tunnels and the wide hall report nearly the same numbers\n"
                "as the closet, the model is ignoring length entirely.\n");
    return 0;
}
