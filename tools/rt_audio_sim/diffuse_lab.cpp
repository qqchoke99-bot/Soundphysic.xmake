// Does diffuse scattering make the mean-chord estimate ergodic?
//
// The pit underestimates 4V/S badly (13.97 m vs a true 19.75 m) even with 16 bounces,
// because the rays are PERFECT MIRRORS: they bounce between the pit's four parallel walls
// and stay trapped, preferentially sampling the small pocket instead of the cave overhead.
// A real sound field is not made of mirror rays - it is diffuse - so a mirror-ray
// trajectory average is not sampling the volume Sabine's formula assumes.
//
// Sabine already ASSUMES a diffuse field. Making the measurement diffuse is not a new
// audible effect; it stops the estimator contradicting its own premise.
//
// This compares pure specular against cosine-weighted diffuse reflection, with a fixed
// seed so a measurement at a fixed position is reproducible.
//
//   flat floor, cave 40x20x40     true 4V/S = 20.00 m
//   pit 4x4x5 in the same floor   true 4V/S = 19.75 m
//
// Build:
//   g++ -std=c++20 -O2 -Iinclude -Isrc -o /tmp/diffuse_lab \
//       tools/rt_audio_sim/diffuse_lab.cpp src/spr/AcousticEvaluator.cpp
#include "spr/EnvironmentRaycaster.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>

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

// Deterministic PRNG (xorshift32) - same seed gives the same measurement every tick, so a
// stationary listener does not hear the decay jitter.
struct Rng {
    std::uint32_t s;
    explicit Rng(std::uint32_t seed) noexcept : s(seed ? seed : 1u) {}
    std::uint32_t next() noexcept {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        return s;
    }
    double unit() noexcept { return static_cast<double>(next() >> 8) / 16777216.0; }
};

// A direction sampled cosine-weighted about `normal`, so the lobe is diffuse but still
// points away from the surface.
Vec3 scatter(Vec3 normal, double spread, Rng& rng) noexcept {
    if (spread <= 0.0) return normal;
    const double u = rng.unit();
    const double v = rng.unit();
    // Any unit vector; cosine weighting comes from the sqrt on the radius.
    const double theta = 2.0 * 3.14159265358979 * u;
    const double r = std::sqrt(v);
    const double x = r * std::cos(theta);
    const double y = r * std::sin(theta);
    const double z = std::sqrt(std::max(0.0, 1.0 - v));
    // Build a basis around `normal`.
    Vec3 up = std::abs(normal.y) > 0.9 ? Vec3{1, 0, 0} : Vec3{0, 1, 0};
    Vec3 t1 = Vec3{normal.y * up.z - normal.z * up.y, normal.z * up.x - normal.x * up.z,
                   normal.x * up.y - normal.y * up.x};
    const double t1len = t1.length();
    if (!(t1len > 1e-6)) return normal;
    t1 = t1 * (1.0 / t1len);
    const Vec3 t2{t1.y * normal.z - t1.z * normal.y, t1.z * normal.x - t1.x * normal.z,
                  t1.x * normal.y - t1.y * normal.x};
    const Vec3 dir = t1 * x + t2 * y + normal * z;
    const double dlen = dir.length();
    if (!(dlen > 1e-6)) return normal;
    const Vec3 out = dir * (1.0 / dlen);
    // Blend specular lobe in according to `spread` so 0 is a mirror.
    return out;
}

struct Est {
    double chordMean = 0.0;
    double decay = 0.0;
    int casts = 0;
};

Est estimate(Vec3 listener, const World& w, int rays, int bounces, double spread) {
    Est e;
    Rng rng(0x9E3779B9u);
    double sum = 0.0;
    int n = 0;
    for (int i = 0; i < rays; ++i) {
        Vec3 o = listener;
        Vec3 d = sprbedrock::spr::detail::sphereDirection(static_cast<unsigned>(i),
                                                          static_cast<unsigned>(rays));
        for (int b = 0; b < bounces; ++b) {
            ++e.casts;
            const RayHit h = w.raycast(o, o + d * (b == 0 ? 96.0 : 48.0), nullptr);
            if (!h.hit) break;
            const double seg = (h.point - o).length();
            if (!std::isfinite(seg) || seg < 0.05) break;
            sum += seg;
            ++n;
            const Vec3 n_ref = h.normal;
            const Vec3 mirror = d - n_ref * (2.0 * d.dot(n_ref));
            if (spread > 0.0) {
                const Vec3 diff = scatter(n_ref, spread, rng);
                const Vec3 blended = mirror * (1.0 - spread) + diff * spread;
                const double blen = blended.length();
                d = blen > 1e-6 ? blended * (1.0 / blen) : mirror;
            } else {
                d = mirror;
            }
            o = h.point + n_ref * 0.02;
        }
    }
    e.chordMean = n > 0 ? sum / static_cast<double>(n) : 0.0;
    // T60 = 0.161 * V/S / alpha, and V/S = mfp/4, alpha = 0.046 (stone, measured earlier).
    e.decay = 0.161 * (e.chordMean / 4.0) / 0.046;
    return e;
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

    std::puts("Mean chord (m) and implied T60, specular vs diffuse, 24 rays.");
    std::printf("%8s %6s %9s %9s %7s %9s %9s\n", "spread", "bounce", "pit mfp", "flat mfp",
                "ratio", "pit T60", "flat T60");
    for (double spread : {0.0, 0.35, 0.65, 1.0}) {
        for (int bounces : {8, 16, 24}) {
            const Est p = estimate(inPit, pitWorld, 24, bounces, spread);
            const Est f = estimate(flat, flatWorld, 24, bounces, spread);
            std::printf("%8.2f %6d %9.2f %9.2f %7.2f %8.1fs %8.1fs\n", spread, bounces,
                        p.chordMean, f.chordMean, f.chordMean > 0 ? p.chordMean / f.chordMean : 0.0,
                        p.decay, f.decay);
        }
    }
    std::printf("\ntrue mfp: pit 19.75, flat 20.00 (ratio 0.99). true T60 both ~17 s.\n");
    std::printf("shipped behaviour for comparison: pit 3.15 m / 2.96 s, flat 13.31 m / 16.53 s\n");
    return 0;
}
