// "When I'm in a small gap in a big cave, it measures the small gap, not the cave."
//                                                                      (RT Audio (Beta))
//
// The shape being tested is a PIT: a small pocket in the floor of a large cave, open to the
// cave above. That is the reading that matches "small gap ... that have a hole in cave on
// ground" - you are standing in a hole in the cave floor, with the whole cave overhead.
//
//     +=========================== 40 x 20 x 40 cave ===========================+
//     |                                                                         |
//     |                                  big open volume overhead               |
//     |                                                                         |
//     +========[ pit 4 x 4, 5 deep ]===========================================+
//              |   listener |     <- open at the TOP, so the cave is visible
//              +------------+
//
// Control: the SAME listener position with the floor flat. The only difference is whether
// the pit exists, so any large drop in the measured decay is caused by the pit dragging the
// estimate down.
//
// Build:
//   g++ -std=c++20 -O2 -Iinclude -Isrc -o /tmp/pit_probe \
//       tools/rt_audio_sim/pit_probe.cpp src/spr/AcousticEvaluator.cpp
#include "spr/RoomAcousticController.hpp"

#include <cmath>
#include <cstdio>

namespace {

using sprbedrock::spr::BlockPos;
using sprbedrock::spr::RayHit;
using sprbedrock::spr::Vec3;

struct Shape {
    // The cave interior.
    int caveX0 = 0, caveX1 = 39;
    int caveY0 = 0, caveY1 = 19;
    int caveZ0 = 0, caveZ1 = 39;

    // The pit, carved DOWN out of the cave floor, open at its top (y == caveY0).
    bool hasPit = true;
    int pitX0 = 18, pitX1 = 21;
    int pitY0 = -5, pitY1 = -1;  // below the cave floor
    int pitZ0 = 18, pitZ1 = 21;

    bool isAir(BlockPos b) const noexcept {
        const bool inCave = b.x >= caveX0 && b.x <= caveX1 && b.y >= caveY0 && b.y <= caveY1 &&
                            b.z >= caveZ0 && b.z <= caveZ1;
        if (inCave) return true;
        const bool inPit = hasPit && b.x >= pitX0 && b.x <= pitX1 && b.y >= pitY0 &&
                           b.y <= pitY1 && b.z >= pitZ0 && b.z <= pitZ1;
        return inPit;
    }
};

class PitWorld final : public sprbedrock::spr::IBlockWorld {
public:
    explicit PitWorld(Shape s) noexcept : s_(s) {}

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
            if (s_.isAir(b)) continue;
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

    Shape s_;
};

struct Dist {
    int cast = 0;
    int hit = 0;
    int escaped = 0;
    int farHits = 0;   // beyond 12 m: the cave, not the pocket
    double mean = 0.0;
    // Upward rays only: this is "how big is the volume over my head", which is the
    // information needed to tell a closed pocket apart from a pocket inside a cave.
    int upCast = 0;
    int upHit = 0;
    double upMean = 0.0;
    double downMean = 0.0;  // floor-bound walls
};

Dist measureDistances(Vec3 listener, const sprbedrock::spr::IBlockWorld& world, float maxDistance) {
    constexpr std::uint32_t kCount = 512;
    Dist d;
    double sum = 0.0, upSum = 0.0, downSum = 0.0;
    int downHit = 0;
    for (std::uint32_t i = 0; i < kCount; ++i) {
        const Vec3 dir = sprbedrock::spr::detail::sphereDirection(i, kCount);
        const bool upward = dir.y >= 0.35;
        const Vec3 to = listener + dir * static_cast<double>(maxDistance);
        const RayHit hit = world.raycast(listener, to, nullptr);
        ++d.cast;
        if (!hit.hit) {
            ++d.escaped;
            continue;
        }
        const double dist = (hit.point - listener).length();
        if (!std::isfinite(dist) || dist < 0.05) continue;
        ++d.hit;
        if (dist > 12.0) ++d.farHits;
        sum += std::min(dist, static_cast<double>(maxDistance));
        if (upward) { ++d.upHit; upSum += std::min(dist, static_cast<double>(maxDistance)); }
        if (dir.y <= -0.35) { ++downHit; downSum += dist; }
    }
    d.mean = d.hit > 0 ? sum / d.hit : 0.0;
    d.upMean = d.upHit > 0 ? upSum / d.upHit : 0.0;
    d.downMean = downHit > 0 ? downSum / downHit : 0.0;
    return d;
}

}  // namespace

int main() {
    // Bottom of the pit, and the identical spot with the floor flat.
    const Vec3 inPit{19.5, -4.5, 19.5};
    const Vec3 flatFloor{19.5, 0.5, 19.5};

    Shape withPit;
    PitWorld pitWorld(withPit);
    Shape noPit = withPit;
    noPit.hasPit = false;
    PitWorld flatWorld(noPit);

    std::puts("Cave 40x20x40. Pit 4x4 wide, 5 deep, open at the top.\n");

    const Dist dPit = measureDistances(inPit, pitWorld, 48.0f);
    const Dist dFlat = measureDistances(flatFloor, flatWorld, 48.0f);

    std::printf("%-26s %6s %6s %8s %9s %12s\n", "case", "cast", "hit", "escaped", "far>12m",
                "mean wall");
    std::printf("%-26s %6d %6d %8d %9d %10.2f m\n", "in the pit", dPit.cast, dPit.hit,
                dPit.escaped, dPit.farHits, dPit.mean);
    std::printf("%-26s %6d %6d %8d %9d %10.2f m\n", "same spot, flat floor", dFlat.cast, dFlat.hit,
                dFlat.escaped, dFlat.farHits, dFlat.mean);

    sprbedrock::spr::RoomAcousticController pitCtl;
    pitCtl.setUseMeasuredRoomGeometry(true);
    const auto pitSnap = pitCtl.evaluateNow(pitWorld, inPit);

    sprbedrock::spr::RoomAcousticController flatCtl;
    flatCtl.setUseMeasuredRoomGeometry(true);
    const auto flatSnap = flatCtl.evaluateNow(flatWorld, flatFloor);

    // What SPP itself reports, since it already tries to discount bare-floor returns.
    const auto baseInPit = sprbedrock::spr::measureEnvironment(pitWorld, inPit, {});
    const auto baseFlat = sprbedrock::spr::measureEnvironment(flatWorld, flatFloor, {});
    const auto sppPit = sprbedrock::spr::measureSppRoom(pitWorld, inPit, baseInPit, nullptr);
    const auto sppFlat = sprbedrock::spr::measureSppRoom(flatWorld, flatFloor, baseFlat, nullptr);

    std::printf("\n%-34s %10s %10s\n", "SPP field", "in pit", "flat floor");
    auto row = [](const char* name, float a, float b) {
        std::printf("%-34s %10.3f %10.3f\n", name, static_cast<double>(a),
                    static_cast<double>(b));
    };
    row("meanVisibleDistance", sppPit.meanVisibleDistance, sppFlat.meanVisibleDistance);
    row("visibleReturns", static_cast<float>(sppPit.visibleReturns),
        static_cast<float>(sppFlat.visibleReturns));
    row("hits", static_cast<float>(sppPit.hits), static_cast<float>(sppFlat.hits));
    row("portVisibility", sppPit.portVisibility, sppFlat.portVisibility);
    row("portDistanceMeters", sppPit.portDistanceMeters, sppFlat.portDistanceMeters);
    row("lateVisibility", sppPit.lateVisibility, sppFlat.lateVisibility);
    row("decaySeconds (cube)", sppPit.decaySeconds, sppFlat.decaySeconds);

    const auto dirPit = sprbedrock::spr::measureDirectionalRoom(pitWorld, inPit);
    const auto dirFlat = sprbedrock::spr::measureDirectionalRoom(flatWorld, flatFloor);
    std::printf("\n%-34s %10s %10s\n", "directional field", "in pit", "flat floor");
    auto drow = [](const char* name, float a, float b) {
        std::printf("%-34s %10.3f %10.3f\n", name, static_cast<double>(a),
                    static_cast<double>(b));
    };
    drow("corridorLength", dirPit.corridorLength, dirFlat.corridorLength);
    drow("minLateralSpan", dirPit.minLateralSpan, dirFlat.minLateralSpan);
    drow("verticalSpan", dirPit.verticalSpan, dirFlat.verticalSpan);
    drow("effectiveEnclosure", dirPit.effectiveEnclosure, dirFlat.effectiveEnclosure);
    drow("effectiveAbsorption", dirPit.effectiveAbsorption, dirFlat.effectiveAbsorption);
    drow("ceilingCoverage", dirPit.ceilingCoverage, dirFlat.ceilingCoverage);
    drow("sabineDecaySeconds", dirPit.sabineDecaySeconds, dirFlat.sabineDecaySeconds);
    drow("echoDistance", dirPit.echoDistance, dirFlat.echoDistance);

    std::printf("\n%-34s %10s %10s\n", "ray class", "in pit", "flat floor");
    std::printf("%-34s %10.2f %10.2f\n", "mean, all hits", dPit.mean, dFlat.mean);
    std::printf("%-34s %10.2f %10.2f\n", "mean, upward rays (overhead)", dPit.upMean, dFlat.upMean);
    std::printf("%-34s %10.2f %10.2f\n", "mean, downward rays (floor)", dPit.downMean, dFlat.downMean);
    std::printf("%-34s %10d %10d\n", "upward hits / cast", dPit.upHit, dFlat.upHit);

    std::printf("\nRT Audio decay, in the pit        = %6.2f s\n",
                static_cast<double>(pitSnap.decaySeconds));
    std::printf("RT Audio decay, flat floor there  = %6.2f s\n",
                static_cast<double>(flatSnap.decaySeconds));
    std::printf("ratio pit/flat = %.2f\n",
                pitSnap.decaySeconds > 0.0f
                    ? static_cast<double>(pitSnap.decaySeconds / flatSnap.decaySeconds)
                    : 0.0);
    return 0;
}
