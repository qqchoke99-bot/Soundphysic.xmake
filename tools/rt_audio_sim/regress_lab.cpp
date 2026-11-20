// Does the chord-based mean free path regress ordinary spaces?
//
// The pit fix replaces "distance to the first surface I can see" with the mean chord length
// along diffuse bounce paths (mean-chord theorem: E[chord] = 4V/S, the quantity Sabine
// actually needs). A fix that cures pits but over-reverberates bedrooms is not a fix, so
// this sweeps the spaces that matter and compares shipped against candidate.
//
// Build:
//   g++ -std=c++20 -O2 -Iinclude -Isrc -o /tmp/regress_lab \
//       tools/rt_audio_sim/regress_lab.cpp src/spr/AcousticEvaluator.cpp
#include "spr/EnvironmentRaycaster.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using sprbedrock::spr::BlockPos;
using sprbedrock::spr::RayHit;
using sprbedrock::spr::Vec3;

struct Rng {
    std::uint32_t s;
    explicit Rng(std::uint32_t seed) noexcept : s(seed ? seed : 1u) {}
    std::uint32_t next() noexcept { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    double unit() noexcept { return static_cast<double>(next() >> 8) / 16777216.0; }
};

// A scene is a box interior plus optional extra carve-outs (pits, annexes).
struct Scene {
    std::string name;
    int x0 = 0, y0 = 0, z0 = 0, x1 = 0, y1 = 0, z1 = 0;
    std::vector<Scene> extras;  // carved out as air too
    Vec3 listener{0, 0, 0};
    bool floorOpenBelow = false;  // true = open sky above (no ceiling)

    bool isAir(BlockPos b) const noexcept {
        if (!floorOpenBelow && b.x >= x0 && b.x <= x1 && b.y >= y0 && b.y <= y1 && b.z >= z0 &&
            b.z <= z1) {
            return true;
        }
        if (floorOpenBelow && b.x >= x0 && b.x <= x1 && b.y >= y0 && (b.y <= y1) && b.z >= z0 &&
            b.z <= z1) {
            return true;
        }
        for (const auto& e : extras) {
            if (e.isAir(b)) return true;
        }
        return false;
    }
};

class World final : public sprbedrock::spr::IBlockWorld {
public:
    explicit World(Scene s) noexcept : s_(std::move(s)) {}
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
    Scene s_;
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

// RT Audio candidate: diffuse chord walk.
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

// Analytic 4V/S for a box, for the scenes where that is the right truth value.
double trueMfpBox(double x, double y, double z) {
    const double V = x * y * z;
    const double S = 2.0 * (x * y + y * z + x * z);
    return 4.0 * V / S;
}

void row(const char* name, double shippedMfp, double newMfp, double trueMfp, double alpha) {
    const double tShipped = 0.161 * (shippedMfp / 4.0) / alpha;
    const double tNew = 0.161 * (newMfp / 4.0) / alpha;
    const double tTrue = trueMfp > 0 ? 0.161 * (trueMfp / 4.0) / alpha : 0.0;
    std::printf("%-26s %8.2f %8.2f %8.2f   %7.1f %7.1f %7.1f  %s\n", name, shippedMfp, newMfp,
                trueMfp, tShipped, tNew, tTrue,
                tTrue > 0 ? (std::abs(tNew - tTrue) < std::abs(tShipped - tTrue) ? "better"
                                                                                 : "WORSE")
                          : "-");
}

}  // namespace

int main() {
    constexpr double kAlpha = 0.046;  // measured stone absorption

    struct Case {
        const char* name;
        Scene scene;
        double trueMfp;
    };

    std::vector<Case> cases;

    auto box = [](const char* name, int sx, int sy, int sz, double* truth) {
        Scene s;
        s.name = name;
        s.x0 = 0; s.y0 = 0; s.z0 = 0;
        s.x1 = sx - 1; s.y1 = sy - 1; s.z1 = sz - 1;
        s.listener = Vec3{sx / 2.0, sy / 2.0, sz / 2.0};
        *truth = trueMfpBox(sx, sy, sz);
        return s;
    };

    double t = 0.0;
    cases.push_back({"3x3x3 closet", box("closet", 3, 3, 3, &t), t});
    cases.push_back({"7x4x9 room", box("room", 7, 4, 9, &t), t});
    cases.push_back({"16x6x16 hall", box("hall", 16, 6, 16, &t), t});
    cases.push_back({"3x3x40 tunnel", box("tunnel", 3, 3, 40, &t), t});
    cases.push_back({"40x20x40 cave", box("cave", 40, 20, 40, &t), t});

    // Pit scene: true V/S from hand computation (cave + 4x4x5 pit).
    {
        Scene s;
        s.name = "pit in cave floor";
        s.x0 = 0; s.y0 = 0; s.z0 = 0;
        s.x1 = 39; s.y1 = 19; s.z1 = 39;
        Scene pit;
        pit.x0 = 18; pit.x1 = 21; pit.y0 = -5; pit.y1 = -1; pit.z0 = 18; pit.z1 = 21;
        s.extras.push_back(pit);
        s.listener = Vec3{19.5, -4.5, 19.5};
        const double V = 40.0 * 20 * 40 + 4.0 * 4 * 5;
        const double S = 2.0 * (40 * 20 + 20 * 40 + 40 * 40) + (2.0 * (4 * 4 + 4 * 5 + 5 * 4) - 16.0);
        cases.push_back({"pit in cave floor", s, 4.0 * V / S});
    }

    std::puts("candidate = diffuse chord mean, 24 rays x 16 bounces\n");
    std::printf("%-26s %8s %8s %8s   %7s %7s %7s  %s\n", "scene", "mfp old", "mfp new",
                "mfp true", "T60old", "T60new", "T60tru", "verdict");
    for (const auto& c : cases) {
        World w(c.scene);
        const auto base = sprbedrock::spr::measureEnvironment(w, c.scene.listener, {});
        const double shippedMfp = static_cast<double>(base.probe.meanFreePath);
        const double newMfp = chordMfp(c.scene.listener, w, 24, 16);
        row(c.name, shippedMfp, newMfp, c.trueMfp, kAlpha);
    }
    return 0;
}
