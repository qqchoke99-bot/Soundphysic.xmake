// "I'm in a small gap in a big cave, and the mod measures me as if I'm in the small gap,
//  not in the cave."  (RT Audio (Beta))
//
// The user's geometry, made concrete:
//
//     +-------------------------- big cave 40 x 20 x 40 --------------------------+
//     |                                                                          |
//     |                                                    ceiling / walls       |
//     |   +----- alcove 5 x 3 x 4 -----+                                         |
//     |   |   listener + source here   |   <- only a 1 x 1 hole connects us      |
//     |   +--------------[ hole ]------+      to the cave (the "hole in the ground")
//     |                                                                          |
//     +--------------------------------------------------------------------------+
//
// The question is whether the room model discovers the cave, or whether it sees only the
// inside of the alcove.
//
// The suspected mechanism (read straight out of EnvironmentRaycaster.hpp): a ray that
// escapes through the hole never hits anything, and the accumulate loop does
//
//     if (!hit.hit) continue;          // <-- escaped rays contribute NOTHING
//
// so `meanDistance` is the mean over rays that HIT, not over rays cast. Every ray that
// finds the cave's far, distant walls is therefore discarded, and the only rays that
// survive are the ones bouncing off the alcove's own near walls. The mean of a sample that
// has been filtered to "near things only" is biased low - and Sabine decay is
// proportional to mean free path.
//
// This probe prints, for each case, the escaped-ray count and the mean wall distance so
// the bias is visible as a number rather than an argument.
//
// Build:
//   g++ -std=c++20 -O2 -Iinclude -Isrc -o /tmp/alcove_probe \
//       tools/rt_audio_sim/alcove_probe.cpp src/spr/AcousticEvaluator.cpp
#include "spr/RoomAcousticController.hpp"

#include <cmath>
#include <cstdio>

namespace {

using sprbedrock::spr::BlockPos;
using sprbedrock::spr::RayHit;
using sprbedrock::spr::Vec3;

// Solid = anything outside the carved region. `alcove` carves an extra pocket that only
// touches the cave through a 1x1 hole.
struct Cave {
    int caveX0 = 0, caveY0 = 0, caveZ0 = 0;
    int caveX1 = 39, caveY1 = 19, caveZ1 = 39;

    // The alcove must be fully OUTSIDE the cave, separated by one block of stone at
    // x = -1. (A first version overlapped them, which silently opened the wall and made
    // the hole irrelevant - the probe reported identical numbers for both cases.)
    bool hasAlcove = true;
    int alcX0 = -6, alcY0 = 0, alcZ0 = 17;
    int alcX1 = -2, alcY1 = 2, alcZ1 = 21;

    bool hasHole = true;
    // The 1x1 connection, in the alcove's x=caveX0 wall.
    int holeY = 0, holeZ = 19;

    bool isAir(BlockPos b) const noexcept {
        const bool inCave = b.x >= caveX0 && b.x <= caveX1 && b.y >= caveY0 && b.y <= caveY1 &&
                            b.z >= caveZ0 && b.z <= caveZ1;
        const bool inAlcove = hasAlcove && b.x >= alcX0 && b.x <= alcX1 && b.y >= alcY0 &&
                              b.y <= alcY1 && b.z >= alcZ0 && b.z <= alcZ1;
        if (inCave || inAlcove) return true;
        // The hole punches through the wall that separates alcove x=alcX1 from cave x=caveX0.
        if (hasHole && hasAlcove && b.x == caveX0 - 1 && b.y == holeY && b.z == holeZ) return true;
        return false;
    }
};

class CaveWorld final : public sprbedrock::spr::IBlockWorld {
public:
    explicit CaveWorld(Cave c) noexcept : c_(c) {}

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        const Vec3 delta = to - from;
        const double length = delta.length();
        if (length <= 0.0) return {};
        const Vec3 dir = delta * (1.0 / length);
        constexpr double kStep = 0.01;
        const int steps = static_cast<int>(length / kStep);
        for (int i = 1; i <= steps; ++i) {
            const Vec3 p = from + dir * (static_cast<double>(i) * kStep);
            const BlockPos b{static_cast<int>(std::floor(p.x)),
                             static_cast<int>(std::floor(p.y)),
                             static_cast<int>(std::floor(p.z))};
            if (ignore != nullptr && b.x == ignore->x && b.y == ignore->y && b.z == ignore->z)
                continue;
            if (c_.isAir(b)) continue;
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

    Cave c_;
};

// Reproduces EnvironmentRaycaster's accumulation exactly, but ALSO counts the rays that
// escaped. The escaped count is what the shipped code throws away.
struct ProbeStats {
    int cast = 0;
    int hit = 0;
    int escaped = 0;
    int farHits = 0;  // hits further away than the alcove itself (i.e. out in the cave)
    double meanHitOnly = 0.0;   // what the shipped code measures
    double meanWithEscapes = 0.0;  // escapes counted at the probe range as "far away"
};

ProbeStats probe(Vec3 listener, const sprbedrock::spr::IBlockWorld& world, float maxDistance) {
    constexpr std::uint32_t kCount = 256;
    ProbeStats s;
    double sumHit = 0.0;
    for (std::uint32_t i = 0; i < kCount; ++i) {
        const Vec3 dir = sprbedrock::spr::detail::sphereDirection(i, kCount);
        const Vec3 to = listener + dir * static_cast<double>(maxDistance);
        const RayHit hit = world.raycast(listener, to, nullptr);
        ++s.cast;
        if (!hit.hit) {
            ++s.escaped;
            sumHit += static_cast<double>(maxDistance);
            continue;
        }
        const double d = (hit.point - listener).length();
        if (!std::isfinite(d) || d < 0.05) {
            ++s.escaped;
            sumHit += static_cast<double>(maxDistance);
            continue;
        }
        ++s.hit;
        if (d > 8.0) ++s.farHits;
        sumHit += std::min(d, static_cast<double>(maxDistance));
    }
    const double hitOnlySum = sumHit - static_cast<double>(s.escaped) * maxDistance;
    s.meanHitOnly = s.hit > 0 ? hitOnlySum / s.hit : 0.0;
    s.meanWithEscapes = sumHit / s.cast;
    return s;
}

}  // namespace

int main() {
    // Listener sits in the alcove, low down near the hole the user described.
    const Vec3 inAlcove{-3.5, 1.0, 19.5};

    std::puts("3x3x4 alcove attached to a 40x20x40 cave, listener inside the alcove.");
    std::puts("'escaped' = rays that left through the hole and never came back.\n");

    Cave open;
    CaveWorld wOpen(open);
    const ProbeStats sOpen = probe(inAlcove, wOpen, 48.0f);

    Cave noHole = open;
    noHole.hasHole = false;
    CaveWorld wNoHole(noHole);
    const ProbeStats sNoHole = probe(inAlcove, wNoHole, 48.0f);

    Cave noAlcove = open;
    noAlcove.hasAlcove = false;
    noAlcove.hasHole = false;
    CaveWorld wCaveOnly(noAlcove);
    const ProbeStats sCaveOnly = probe(Vec3{20.0, 5.0, 20.0}, wCaveOnly, 48.0f);

    std::printf("%-32s %6s %6s %8s %10s %14s %16s\n", "case", "cast", "hit", "escaped",
                "far hits", "mean (shipped)", "mean (escapes=far)");
    std::printf("%-32s %6d %6d %8d %10d %12.2f m %14.2f m\n", "alcove, hole -> cave", sOpen.cast,
                sOpen.hit, sOpen.escaped, sOpen.farHits, sOpen.meanHitOnly, sOpen.meanWithEscapes);
    std::printf("%-32s %6d %6d %8d %10d %12.2f m %14.2f m\n", "alcove, sealed (no hole)", sNoHole.cast,
                sNoHole.hit, sNoHole.escaped, sNoHole.farHits, sNoHole.meanHitOnly, sNoHole.meanWithEscapes);
    std::printf("%-32s %6d %6d %8d %10d %12.2f m %14.2f m\n", "open cave, centre", sCaveOnly.cast,
                sCaveOnly.hit, sCaveOnly.escaped, sCaveOnly.farHits, sCaveOnly.meanHitOnly,
                sCaveOnly.meanWithEscapes);

    std::printf("\nRays that reach the cave and are then thrown away: %d of %d (%.0f%%)\n",
                sOpen.escaped, sOpen.cast,
                100.0 * static_cast<double>(sOpen.escaped) / static_cast<double>(sOpen.cast));

    // What the shipped controller actually reports for the same listener.
    sprbedrock::spr::RoomAcousticController ctl;
    ctl.setUseMeasuredRoomGeometry(true);  // RT Audio (Beta)
    const auto snap = ctl.evaluateNow(wOpen, inAlcove);
    std::printf("controller (RT Audio) decay = %.2f s, valid = %s\n",
                static_cast<double>(snap.decaySeconds), snap.valid ? "yes" : "no");
    return 0;
}
