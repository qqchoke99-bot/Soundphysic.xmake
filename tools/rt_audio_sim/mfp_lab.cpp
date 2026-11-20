// Pick an operating point for the mean-free-path estimate, against analytic ground truth.
//
// By the mean-chord theorem, the average length of a chord between two wall hits inside a
// cavity equals 4V/S - the same quantity Sabine needs. That makes "average the bounce
// segments" the physically correct estimator, and it has one property the shipped
// "distance to the first surface" does not: a ray that shoots up out of a pit and crosses
// the whole cave contributes one long chord, so a small pocket cannot drag the answer down
// just by being close to the listener.
//
// This measures how many bounces and rays are needed before the estimate is usable, and
// what it costs. Two geometries, both with hand-computed V and S:
//
//   flat floor, cave 40x20x40     V/S = 5.000  -> mfp = 20.00 m
//   pit 4x4x5 in the same floor   V/S = 4.938  -> mfp = 19.75 m
//
// Build:
//   g++ -std=c++20 -O2 -Iinclude -Isrc -o /tmp/mfp_lab \
//       tools/rt_audio_sim/mfp_lab.cpp src/spr/AcousticEvaluator.cpp
#include "spr/EnvironmentRaycaster.hpp"

#include <algorithm>
#include <chrono>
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
        if (b.x >= 0 && b.x <= 39 && b.y >= 0 && b.y <= 19 && b.z >= 0 && b.z <= 39) return true;
        return hasPit && b.x >= 18 && b.x <= 21 && b.y >= -5 && b.y <= -1 && b.z >= 18 && b.z <= 21;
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
        const int steps = static_cast<int>(length / 0.01);
        for (int i = 1; i <= steps; ++i) {
            const Vec3 p = from + dir * (static_cast<double>(i) * 0.01);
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

struct Result {
    double chordMean = 0.0;   // every bounce segment
    int casts = 0;
    double ms = 0.0;
};

Result run(Vec3 listener, const World& w, int rays, int bounces) {
    Result r;
    double sum = 0.0;
    int n = 0;
    for (int i = 0; i < rays; ++i) {
        Vec3 o = listener;
        Vec3 d = sprbedrock::spr::detail::sphereDirection(static_cast<unsigned>(i),
                                                          static_cast<unsigned>(rays));
        for (int b = 0; b < bounces; ++b) {
            ++r.casts;
            const RayHit h = w.raycast(o, o + d * (b == 0 ? 96.0 : 48.0), nullptr);
            if (!h.hit) break;
            const double seg = (h.point - o).length();
            if (!std::isfinite(seg) || seg < 0.05) break;
            sum += seg;
            ++n;
            d = d - h.normal * (2.0 * d.dot(h.normal));
            o = h.point + h.normal * 0.02;
        }
    }
    r.chordMean = n > 0 ? sum / static_cast<double>(n) : 0.0;
    return r;
}

}  // namespace

int main() {
    const Vec3 inPit{19.5, -4.5, 19.5};
    const Vec3 flat{19.5, 0.5, 19.5};
    Shape pitShape;
    Shape flatShape = pitShape;
    flatShape.hasPit = false;
    World pitWorld(pitShape);
    World flatWorld(flatShape);

    constexpr double kTruePit = 19.75;
    constexpr double kTrueFlat = 20.00;

    std::puts("Mean chord length (all bounce segments) vs the true 4V/S.\n");
    std::printf("%6s %6s %10s %10s %8s %10s\n", "rays", "bounce", "pit est", "flat est", "ratio",
                "casts");
    for (int rays : {24, 48, 96}) {
        for (int bounces : {4, 8, 16, 24, 32}) {
            const Result p = run(inPit, pitWorld, rays, bounces);
            const Result f = run(flat, flatWorld, rays, bounces);
            std::printf("%6d %6d %9.2f%s %9.2f%s %8.2f %10d\n", rays, bounces, p.chordMean,
                        (std::abs(p.chordMean - kTruePit) / kTruePit < 0.15) ? "*" : " ",
                        f.chordMean,
                        (std::abs(f.chordMean - kTrueFlat) / kTrueFlat < 0.15) ? "*" : " ",
                        f.chordMean > 0 ? p.chordMean / f.chordMean : 0.0, p.casts);
        }
    }
    std::printf("\ntrue: pit %.2f m, flat %.2f m, ratio %.3f   (* = within 15%%)\n", kTruePit,
                kTrueFlat, kTruePit / kTrueFlat);

    std::puts("\nCost of the whole estimator call (384 rays dominates; measured per call):");
    for (int bounces : {3, 8, 16, 32}) {
        const auto t0 = std::chrono::steady_clock::now();
        constexpr int kIters = 40;
        for (int k = 0; k < kIters; ++k) (void)run(flat, flatWorld, 384, bounces);
        const auto t1 = std::chrono::steady_clock::now();
        std::printf("  384 rays x %2d bounces: %6.2f ms\n", bounces,
                    std::chrono::duration<double, std::milli>(t1 - t0).count() / kIters);
    }
    return 0;
}
