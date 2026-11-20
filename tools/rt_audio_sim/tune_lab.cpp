// Choose the production operating point for the diffuse chord estimate.
//
// Constraints:
//   - it runs inside the room measurement tick (every 500 ms), so it must be cheap;
//   - a listener who is standing still must not hear the decay wobble, so the estimate
//     has to be stable under tiny position changes;
//   - it has to be right in a pit AND in an ordinary room.
//
// This sweeps rays/bounces for accuracy, cost, and stability.
//
// Build:
//   g++ -std=c++20 -O2 -Iinclude -Isrc -o /tmp/tune_lab \
//       tools/rt_audio_sim/tune_lab.cpp src/spr/AcousticEvaluator.cpp
#include "spr/EnvironmentRaycaster.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>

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
    Shape s_;
};

struct Rng {
    std::uint32_t s;
    explicit Rng(std::uint32_t seed) noexcept : s(seed ? seed : 1u) {}
    std::uint32_t next() noexcept { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    double unit() noexcept { return static_cast<double>(next() >> 8) / 16777216.0; }
};

Vec3 scatterAbout(Vec3 n, Rng& rng) noexcept {
    const double u = rng.unit(), v = rng.unit();
    const double theta = 2.0 * 3.14159265358979 * u;
    const double r = std::sqrt(v);
    const double x = r * std::cos(theta), y = r * std::sin(theta),
                 z = std::sqrt(std::max(0.0, 1.0 - v));
    const Vec3 up = std::abs(n.y) > 0.9 ? Vec3{1, 0, 0} : Vec3{0, 1, 0};
    Vec3 t1{n.y * up.z - n.z * up.y, n.z * up.x - n.x * up.z, n.x * up.y - n.y * up.x};
    const double l1 = t1.length();
    if (!(l1 > 1e-6)) return n;
    t1 = t1 * (1.0 / l1);
    const Vec3 t2{t1.y * n.z - t1.z * n.y, t1.z * n.x - t1.x * n.z, t1.x * n.y - t1.y * n.x};
    const Vec3 d = t1 * x + t2 * y + n * z;
    const double dl = d.length();
    return dl > 1e-6 ? d * (1.0 / dl) : n;
}

double chordMfp(Vec3 listener, const World& w, int rays, int bounces) {
    Rng rng(0x9E3779B9u);
    double sum = 0.0;
    int n = 0;
    for (int i = 0; i < rays; ++i) {
        Vec3 o = listener;
        Vec3 d = sprbedrock::spr::detail::sphereDirection(static_cast<unsigned>(i),
                                                          static_cast<unsigned>(rays));
        for (int b = 0; b < bounces; ++b) {
            const RayHit h = w.raycast(o, o + d * (b == 0 ? 96.0 : 48.0), nullptr);
            if (!h.hit) break;
            const double seg = (h.point - o).length();
            if (!std::isfinite(seg) || seg < 0.05) break;
            sum += seg;
            ++n;
            const Vec3 n_ref = h.normal;
            d = scatterAbout(n_ref, rng);
            o = h.point + n_ref * 0.02;
        }
    }
    return n > 0 ? sum / static_cast<double>(n) : 0.0;
}

}  // namespace

int main() {
    Shape pitShape;
    Shape flatShape = pitShape;
    flatShape.hasPit = false;
    World pitWorld(pitShape);
    World flatWorld(flatShape);
    const Vec3 inPit{19.5, -4.5, 19.5};
    const Vec3 flat{19.5, 0.5, 19.5};
    constexpr double kTruePit = 19.75;
    constexpr double kTrueFlat = 20.00;

    std::puts("long-walk sweep: accuracy (pit), bias (flat), and stability under a 5 cm nudge\n");
    std::printf("%5s %7s %8s %7s %8s %7s %9s %8s\n", "rays", "bounce", "pit mfp", "err",
                "flat mfp", "err", "jitter", "ms");
    for (int rays : {8, 12, 16, 24}) {
        for (int bounces : {32, 48, 64, 96}) {
            const auto t0 = std::chrono::steady_clock::now();
            constexpr int kIter = 30;
            double v = 0.0;
            for (int k = 0; k < kIter; ++k) v = chordMfp(inPit, pitWorld, rays, bounces);
            const auto t1 = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count() / kIter;
            const double f = chordMfp(flat, flatWorld, rays, bounces);
            // jitter: spread across tiny nudges, as a fraction of the value
            double lo = 1e9, hi = -1e9;
            for (double dx : {0.0, 0.05, 0.1, 0.2, 0.35, 0.5}) {
                const double m = chordMfp(Vec3{19.5 + dx, -4.5, 19.5}, pitWorld, rays, bounces);
                lo = std::min(lo, m);
                hi = std::max(hi, m);
            }
            std::printf("%5d %7d %8.2f %+6.0f%% %8.2f %+6.0f%% %8.0f%% %7.2fms\n", rays, bounces,
                        v, 100.0 * (v - kTruePit) / kTruePit, f,
                        100.0 * (f - kTrueFlat) / kTrueFlat, 100.0 * (hi - lo) / v, ms);
        }
    }
    return 0;
}
