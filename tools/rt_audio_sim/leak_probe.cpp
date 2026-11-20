// Does the wet path respect the wall that the dry path is blocked by?
//
// User report: "sometimes the sound can leak out when the sound repeat and player position
// are right spot". Geometry:
//
//     x: 1..6        7..8        9..13
//       [ room A  ]  [ wall ]    [ room B ]
//        source                   listener
//
// Direct sound must be occluded. The question is whether the reverb/echo SENDS are also
// attenuated, because that is the "repeat" the user hears leaking.
//
// Prints directGain / sendGain[0..3] / echoSendGain for a listener that can see the source
// and for one behind a solid wall with no opening.
#include "spr/AcousticEvaluator.hpp"

#include <cmath>
#include <cstdio>

namespace {

using sprbedrock::spr::BlockPos;
using sprbedrock::spr::RayHit;
using sprbedrock::spr::Vec3;

class TwoRoomWorld final : public sprbedrock::spr::IBlockWorld {
public:
    explicit TwoRoomWorld(bool hole) noexcept : hole_(hole) {}

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        const Vec3 delta = to - from;
        const double length = delta.length();
        if (length <= 0.0) return {};
        const Vec3 dir = delta * (1.0 / length);
        constexpr double kStep = 0.004;
        const int steps = static_cast<int>(length / kStep);
        for (int i = 1; i <= steps; ++i) {
            const Vec3 p = from + dir * (static_cast<double>(i) * kStep);
            const BlockPos b{static_cast<int>(std::floor(p.x)),
                             static_cast<int>(std::floor(p.y)),
                             static_cast<int>(std::floor(p.z))};
            if (ignore != nullptr && b.x == ignore->x && b.y == ignore->y && b.z == ignore->z)
                continue;
            if (!isSolid(b)) continue;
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

    bool isSolid(BlockPos b) const noexcept {
        if (hole_ && b.x >= 7 && b.x <= 8 && b.y == 2 && b.z == 2) return false;
        const bool roomA = b.x >= 1 && b.x <= 6 && b.y >= 1 && b.y <= 4 && b.z >= 1 && b.z <= 4;
        const bool roomB = b.x >= 9 && b.x <= 13 && b.y >= 1 && b.y <= 4 && b.z >= 1 && b.z <= 4;
        return !(roomA || roomB);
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

    bool hole_ = false;
};

void report(const char* label, const TwoRoomWorld& world, Vec3 listener) {
    sprbedrock::spr::SoundInput in;
    in.source = Vec3{3.5, 2.5, 2.5};
    in.listener = listener;
    in.sourceMaxDistance = 64.0f;
    const auto r = sprbedrock::spr::AcousticEvaluator::evaluate(
        world, sprbedrock::spr::SoundPhysicsConfig{}, in);
    std::printf("%-30s occl=%5.2f directGain=%.3f | send %0.3f %.3f %.3f %.3f | echo=%.3f\n",
                label, r.occlusion, static_cast<double>(r.directGain),
                static_cast<double>(r.sendGain[0]), static_cast<double>(r.sendGain[1]),
                static_cast<double>(r.sendGain[2]), static_cast<double>(r.sendGain[3]),
                static_cast<double>(r.echoSendGain));
}

}  // namespace

int main() {
    std::printf("source at (3.5,2.5,2.5) inside room A\n\n");
    std::printf("%-30s %-8s %-10s %-24s %s\n", "listener", "occl", "directGain", "reverb send 0-3",
                "echo");

    const TwoRoomWorld sealedRoom(false);
    const TwoRoomWorld holedRoom(true);

    report("same room (5.5,2.5,2.5)", sealedRoom, Vec3{5.5, 2.5, 2.5});
    report("through 1x1 hole (11.5,..)", holedRoom, Vec3{11.5, 2.5, 2.5});
    report("behind solid wall (11.5,..)", sealedRoom, Vec3{11.5, 2.5, 2.5});
    report("behind wall, close (9.5,..)", sealedRoom, Vec3{9.5, 2.5, 2.5});

    std::printf("\nIf directGain is heavily reduced while the reverb/echo sends stay near\n"
                "full strength, the wet path ignores the wall the dry path respects - which\n"
                "is exactly \"the repeat leaks out\".\n");
    return 0;
}
