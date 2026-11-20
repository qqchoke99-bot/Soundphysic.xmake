// Which estimator of V/S is actually right?
//
// The pit probe proves the shipped one is badly wrong (2.96 s vs a true ~17 s). Before
// changing production code, this compares candidate estimators against the analytic
// ground truth for two geometries where V/S can be computed exactly by hand.
//
//   flat floor, cave 40x20x40      V/S = 32000/6400 = 5.000  -> mfp = 20.00 m
//   pit 4x4x5 in that cave floor   V/S = 32080/6496 = 4.938  -> mfp = 19.75 m
//
// A correct estimator must report almost the SAME mean free path (mfp = 4V/S) in both,
// because adding a small pit changes the true V/S by 1.2%. The shipped "mean distance to
// the first surface I can see" returns 3.15 vs 13.31 - a factor of 4.2 - because it is a
// LOCAL quantity: standing in a hole puts you close to five surfaces, while the field that
// Sabine describes is a GLOBAL average over the whole reachable volume.
//
// Build:
//   g++ -std=c++20 -O2 -Iinclude -Isrc -o /tmp/estimator_lab \
//       tools/rt_audio_sim/estimator_lab.cpp src/spr/AcousticEvaluator.cpp
#include "spr/EnvironmentRaycaster.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {

using sprbedrock::spr::BlockPos;
using sprbedrock::spr::RayHit;
using sprbedrock::spr::Vec3;

struct Shape {
    bool hasPit = true;
    bool isAir(BlockPos b) const noexcept {
        const bool cave = b.x >= 0 && b.x <= 39 && b.y >= 0 && b.y <= 19 && b.z >= 0 && b.z <= 39;
        if (cave) return true;
        return hasPit && b.x >= 18 && b.x <= 21 && b.y >= -5 && b.y <= -1 && b.z >= 18 &&
               b.z <= 21;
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
        for (int i = 1; i <= steps; ++i) {
            const Vec3 p = from + dir * (static_cast<double>(i) * kStep);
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
    Shape s_;
};

struct Samples {
    std::vector<double> firstLeg;   // distance to first surface
    std::vector<double> allSegments;  // every bounce segment
    std::vector<double> lateSegments; // segments after the first bounce
    int escapes = 0;
    int total = 0;
};

Samples gather(Vec3 listener, const World& w) {
    constexpr std::uint32_t kCount = 512;
    constexpr int kBounces = 3;
    Samples s;
    for (std::uint32_t i = 0; i < kCount; ++i) {
        Vec3 origin = listener;
        Vec3 dir = sprbedrock::spr::detail::sphereDirection(i, kCount);
        for (int b = 0; b < kBounces; ++b) {
            const double range = (b == 0) ? 96.0 : 48.0;
            const RayHit hit = w.raycast(origin, origin + dir * range, b == 0 ? nullptr : nullptr);
            if (!hit.hit) {
                if (b == 0) { ++s.escapes; ++s.total; }
                break;
            }
            const double seg = (hit.point - origin).length();
            if (!std::isfinite(seg) || seg < 0.05) break;
            if (b == 0) { s.firstLeg.push_back(seg); ++s.total; }
            s.allSegments.push_back(seg);
            if (b >= 1) s.lateSegments.push_back(seg);
            const Vec3 n = hit.normal;
            dir = dir - n * (2.0 * dir.dot(n));
            origin = hit.point + n * 0.02;
        }
    }
    return s;
}

double mean(const std::vector<double>& v) {
    if (v.empty()) return 0.0;
    double s = 0.0;
    for (double x : v) s += x;
    return s / static_cast<double>(v.size());
}

double quantile(std::vector<double> v, double q) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const std::size_t i = static_cast<std::size_t>(q * static_cast<double>(v.size() - 1));
    return v[i];
}

void report(const char* name, const Samples& s) {
    const double trueVoverS = (name[0] == 'p') ? 4.938 : 5.000;
    const double trueMfp = 4.0 * trueVoverS;
    std::printf("\n%s   true V/S = %.3f  -> true mean free path 4V/S = %.2f m\n", name, trueVoverS,
                trueMfp);
    std::printf("  %-34s %8.2f m   (error %+6.0f%%)\n", "first leg, mean  [SHIPPED]",
                mean(s.firstLeg), 100.0 * (mean(s.firstLeg) - trueMfp) / trueMfp);
    std::printf("  %-34s %8.2f m   (error %+6.0f%%)\n", "all segments, mean", mean(s.allSegments),
                100.0 * (mean(s.allSegments) - trueMfp) / trueMfp);
    std::printf("  %-34s %8.2f m   (error %+6.0f%%)\n", "segments after 1st bounce, mean",
                mean(s.lateSegments), 100.0 * (mean(s.lateSegments) - trueMfp) / trueMfp);
    std::printf("  %-34s %8.2f m   (error %+6.0f%%)\n", "first leg, 75th percentile",
                quantile(s.firstLeg, 0.75),
                100.0 * (quantile(s.firstLeg, 0.75) - trueMfp) / trueMfp);
    std::printf("  %-34s %8.2f m   (error %+6.0f%%)\n", "first leg, 90th percentile",
                quantile(s.firstLeg, 0.90),
                100.0 * (quantile(s.firstLeg, 0.90) - trueMfp) / trueMfp);
    std::printf("  first-leg mean quantiles: ");
    for (double q : {0.10, 0.25, 0.50, 0.75, 0.90, 0.99}) {
        std::printf("q%.2f=%.1f ", q, quantile(s.firstLeg, q));
    }
    std::printf("\n  escapes %d / %d\n", s.escapes, s.total);
}

}  // namespace

int main() {
    const Vec3 inPit{19.5, -4.5, 19.5};
    const Vec3 flatFloor{19.5, 0.5, 19.5};

    Shape withPit;
    Shape noPit = withPit;
    noPit.hasPit = false;

    World pitWorld(withPit);
    World flatWorld(noPit);

    std::puts("Cave 40x20x40, 512 rays x 3 bounces. Ground truth from hand-computed V and S.");
    const Samples pit = gather(inPit, pitWorld);
    const Samples flat = gather(flatFloor, flatWorld);
    report("pit floor", pit);
    report("flat floor", flat);

    std::printf("\nRatios pit/flat (a correct estimator gives ~1.00, since true V/S differs 1.2%%):\n");
    std::printf("  first leg mean      %.2f\n", mean(pit.firstLeg) / mean(flat.firstLeg));
    std::printf("  all segments mean   %.2f\n", mean(pit.allSegments) / mean(flat.allSegments));
    std::printf("  late segments mean  %.2f\n", mean(pit.lateSegments) / mean(flat.lateSegments));
    std::printf("  first leg q90       %.2f\n",
                quantile(pit.firstLeg, 0.90) / quantile(flat.firstLeg, 0.90));
    return 0;
}
