// Does a source that escapes a sealed room through a one-block gap get heard?
//
// Geometry (all in block units, 1.0 = one Minecraft block):
//
//        x: 0                     7            14
//           [ sealed room ]        [ receiver room ]
//                          ^ gap in the shared wall
//
// The emitter sits inside an otherwise fully sealed room. The only opening is a single
// 1x1 block hole in the wall between the two rooms. The listener stands at increasing
// distance on the far side. This asks the question the user asked: with a one-block
// opening, does the audio get out, and does the listener's *position* decide whether it
// is heard?
//
// Uses the shipped evaluator (spr::AcousticEvaluator::evaluate) unmodified.
#include "spr/AcousticEvaluator.hpp"

#include <cmath>
#include <cstdio>

namespace {

using sprbedrock::spr::BlockPos;
using sprbedrock::spr::RayHit;
using sprbedrock::spr::Vec3;

// Block (x,y,z) is solid unless it is one of the open cells below.
class GapWorld final : public sprbedrock::spr::IBlockWorld {
public:
    GapWorld(int gapX, int gapY, int gapZ) noexcept : gapX_(gapX), gapY_(gapY), gapZ_(gapZ) {}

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
        // Open air: the inner room (x 1..6, y 1..4, z 1..4) and the receiver room
        // (x 9..13, y 1..4, z 1..4), joined only by the single gap block at the shared
        // wall (x 7..8 region).
        const bool innerRoom = b.x >= 1 && b.x <= 6 && b.y >= 1 && b.y <= 4 && b.z >= 1 && b.z <= 4;
        const bool outerRoom = b.x >= 9 && b.x <= 13 && b.y >= 1 && b.y <= 4 && b.z >= 1 && b.z <= 4;
        // The shared wall is 2 blocks thick, so a real one-block hole has to be punched
        // through BOTH layers (x = 7 and x = 8). Opening only one layer leaves the other
        // as a solid wall and the probe silently measures a closed room.
        const bool gap = (b.x >= 7 && b.x <= 8 && b.y == gapY_ && b.z == gapZ_);
        (void)gapX_;
        // The 2-block-thick shared wall spans x = 7 and x = 8.
        const bool wallBand = (b.x == 7 || b.x == 8) && b.y >= 0 && b.y <= 5 && b.z >= 0 && b.z <= 5;
        if (gap) return false;
        if (innerRoom || outerRoom) return false;
        if (wallBand) return true;
        return true;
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

    int gapX_, gapY_, gapZ_;
};

}  // namespace

int main() {
    sprbedrock::spr::SoundPhysicsConfig cfg;  // shipped defaults
    std::printf("[gap] shipped defaults: strictOcclusion=%d occlusionVariation=%.2f "
                "maxOcclusionRays=%u maxOcclusion=%.1f\n",
                cfg.strictOcclusion ? 1 : 0, static_cast<double>(cfg.occlusionVariation),
                cfg.maxOcclusionRays, static_cast<double>(cfg.maxOcclusion));

    // Room A interior centre-ish, emitter well inside and away from the gap wall.
    const Vec3 emitter{3.5, 2.5, 2.5};
    // Single 1x1 opening through the wall at mid-height, centred in z.
    const Vec3 gap{7.5, 2.5, 2.5};

    std::printf("\n%-34s %8s %8s %8s\n", "listener position (x,y,z)", "occl", "gain", "cutoff");
    std::printf("%-34s %8s %8s %8s\n", "", "", "", "");

    struct Case {
        const char* label;
        Vec3 listener;
    };
    const Case cases[] = {
        {"through gap, on axis (11.5,2.5,2.5)", {11.5, 2.5, 2.5}},
        {"through gap, mid (9.5,2.5,2.5)", {9.5, 2.5, 2.5}},
        {"off axis 2 blocks (11.5,2.5,4.5)", {11.5, 2.5, 4.5}},
        {"off axis 4 blocks (11.5,2.5,6.5)", {11.5, 2.5, 6.5}},
        {"behind wall (8.5,2.5,2.5) close", {8.5, 2.5, 2.5}},
        {"inside room A itself (5.5,2.5,2.5)", {5.5, 2.5, 2.5}},
    };

    for (const Case& c : cases) {
        sprbedrock::spr::SoundInput in;
        in.source = emitter;
        in.listener = c.listener;
        in.sourceMaxDistance = 64.0f;
        const auto r = sprbedrock::spr::AcousticEvaluator::evaluate(
            GapWorld(static_cast<int>(std::floor(gap.x)), static_cast<int>(std::floor(gap.y)),
                     static_cast<int>(std::floor(gap.z))),
            cfg, in);
        std::printf("%-34s %8.2f %8.3f %8.3f\n", c.label, r.occlusion,
                    static_cast<double>(r.directGain), static_cast<double>(r.directCutoff));
    }

    // Second geometry: NO gap at all. Should be fully occluded everywhere outside.
    std::printf("\n--- control: same room with no gap (should be blocked) ---\n");
    {
        GapWorld sealed(-999, -999, -999);
        sprbedrock::spr::SoundInput in;
        in.source = emitter;
        in.listener = Vec3{11.5, 2.5, 2.5};
        in.sourceMaxDistance = 64.0f;
        const auto r = sprbedrock::spr::AcousticEvaluator::evaluate(sealed, cfg, in);
        std::printf("%-34s %8.2f %8.3f %8.3f\n", "no gap, outside (11.5,2.5,2.5)", r.occlusion,
                    static_cast<double>(r.directGain), static_cast<double>(r.directCutoff));
    }
    return 0;
}
