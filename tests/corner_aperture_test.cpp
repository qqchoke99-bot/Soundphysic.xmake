#include "spr/CornerSoundPath.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>

using namespace sprbedrock::spr;

namespace {

// Same staggered-plane construction as corner_sound_path_test: an infinite
// wall at x = 0 with an opening (z > 0 on one plane, z < 1 on the other).
// The source->listener line is blocked, so a corner path must be found.
struct Wall final : IBlockWorld {
    bool sealed = false;
    RayHit raycast(Vec3 a, Vec3 b, const BlockPos*) const noexcept override {
        RayHit result{};
        result.point = b;
        if ((a.x < 0 && b.x >= 0) || (a.x > 0 && b.x <= 0)) {
            const double t = -a.x / (b.x - a.x);
            const Vec3 hit = a + (b - a) * t;
            if (sealed || hit.z < 0.0) {
                result.hit = true;
                result.point = hit;
                result.normal = {a.x < 0 ? -1.0 : 1.0, 0, 0};
            }
        }
        return result;
    }
    float occlusion(BlockPos) const noexcept override { return 1.0f; }
    float reflectivity(BlockPos) const noexcept override { return 1.0f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }
};

struct Staggered final : IBlockWorld {
    bool sealed = false;
    RayHit raycast(Vec3 a, Vec3 b, const BlockPos*) const noexcept override {
        RayHit result{};
        result.point = b;
        double nearest = 2;
        for (int i = 0; i < 2; ++i) {
            const double x = i ? 1 : -1;
            if (!((a.x < x && b.x >= x) || (a.x > x && b.x <= x))) continue;
            const double t = (x - a.x) / (b.x - a.x);
            const Vec3 h = a + (b - a) * t;
            if ((sealed || (i == 0 ? h.z < 1 : h.z > -1)) && t < nearest) {
                nearest = t;
                result.hit = true;
                result.point = h;
                result.normal = {a.x < x ? -1.0 : 1.0, 0, 0};
            }
        }
        return result;
    }
    float occlusion(BlockPos) const noexcept override { return 1.0f; }
    float reflectivity(BlockPos) const noexcept override { return 1.0f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }
};

} // namespace

int main() {
    // Default is the historical corner floor: an unfound path never claims
    // to be brighter than what callers already apply.
    const CornerSoundPath untouched{};
    assert(untouched.apertureCutoff == 0.16f);

    // One bend through the wall gap: the path clears at the 1.25-block
    // offset (opening adjacent to the direct line), so the aperture
    // brightens toward 0.26 but never exceeds it, and never drops below
    // the 0.16 floor.
    const Vec3 source{-3, 0.5, -0.5}, listener{3, 0.5, -0.5};
    Wall world;
    const auto oneBend = findCornerSoundPath(world, source, listener, 17);
    assert(oneBend.found && oneBend.bendCount == 1);
    assert(oneBend.apertureCutoff >= 0.16f && oneBend.apertureCutoff <= 0.2601f);
    // Adjacent opening must be strictly brighter than the floor.
    assert(oneBend.apertureCutoff > 0.20f);

    // Two bends (staggered walls: sound must swing through both gaps) hold
    // the floor - an extra corner keeps the historical dullness.
    Staggered staggered;
    const Vec3 a{-3, 0.5, 0}, b{3, 0.5, 0};
    const auto twoBend = findCornerSoundPath(staggered, a, b, 32);
    assert(twoBend.found && twoBend.bendCount == 2);
    assert(twoBend.apertureCutoff == 0.16f);

    // Sealed walls find nothing; the default floor is all that remains.
    world.sealed = true;
    const auto sealed = findCornerSoundPath(world, source, listener, 17);
    assert(!sealed.found);
    assert(sealed.apertureCutoff == 0.16f);

    std::printf("corner aperture: PASS\n");
    return 0;
}
