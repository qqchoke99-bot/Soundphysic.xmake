#include "spr/CornerSoundPath.hpp"
#include <cmath>
#include <cstdio>
using namespace sprbedrock::spr;
struct Wall final : IBlockWorld {
    bool sealed = false;
    bool available = true;
    mutable unsigned calls = 0;
    bool queriesAvailable() const noexcept override { return available; }
    RayHit raycast(Vec3 a, Vec3 b, const BlockPos*) const noexcept override {
        ++calls;
        RayHit result{}; result.point = b;
        if ((a.x < 0 && b.x >= 0) || (a.x > 0 && b.x <= 0)) {
            const double t = -a.x / (b.x - a.x);
            const Vec3 hit = a + (b-a)*t;
            if (sealed || hit.z < 0.0) {
                result.hit = true; result.point = hit;
                result.normal = {a.x < 0 ? -1.0 : 1.0, 0, 0};
            }
        }
        return result;
    }
    float occlusion(BlockPos) const noexcept override { return 1; }
    float reflectivity(BlockPos) const noexcept override { return 1; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }
};
// Two infinite staggered walls: no single straight leg crosses both gaps.
struct Staggered final : IBlockWorld {
    bool sealed = false;
    mutable unsigned calls = 0;
    RayHit raycast(Vec3 a, Vec3 b, const BlockPos*) const noexcept override {
        ++calls; RayHit result{}; result.point = b; double nearest = 2;
        for (int i = 0; i < 2; ++i) {
            const double x = i ? 1 : -1;
            if (!((a.x < x && b.x >= x) || (a.x > x && b.x <= x))) continue;
            const double t = (x-a.x)/(b.x-a.x);
            const Vec3 h = a+(b-a)*t;
            if ((sealed || (i == 0 ? h.z < 1 : h.z > -1)) && t < nearest) {
                nearest = t; result.hit = true; result.point = h;
                result.normal = {a.x < x ? -1.0 : 1.0,0,0};
            }
        }
        return result;
    }
    float occlusion(BlockPos) const noexcept override { return 1; }
    float reflectivity(BlockPos) const noexcept override { return 1; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }
};
int main() {
    const Vec3 source{-3,0.5,-0.5}, listener{3,0.5,-0.5};
    Wall world;
    const auto path = findCornerSoundPath(world, source, listener, 17);
    bool ok = path.found && path.bend.z > 0 && path.transmission > 0 &&
              path.transmission < 0.3f && path.casts <= 17 && world.calls == path.casts;
    world.calls = 0; world.sealed = true;
    const auto sealed = findCornerSoundPath(world, source, listener, 17);
    ok = ok && !sealed.found && sealed.casts <= 17;
    world.calls = 0; world.sealed = false;
    const auto noBudget = findCornerSoundPath(world, source, listener, 1);
    ok = ok && !noBudget.found && world.calls == 0;
    world.available = false; world.calls = 0;
    ok = ok && !findCornerSoundPath(world, source, listener, 17).found && world.calls == 0;
    Staggered staggered;
    const Vec3 a{-3,.5,0}, b{3,.5,0};
    auto two = findCornerSoundPath(staggered,a,b,32);
    ok = ok && two.found && two.bendCount == 2 && two.casts <= 32 &&
         two.casts == staggered.calls && two.transmission > 0 && two.transmission < .20f &&
         !staggered.raycast(a,two.firstBend,nullptr).hit &&
         !staggered.raycast(two.firstBend,two.bend,nullptr).hit &&
         !staggered.raycast(two.bend,b,nullptr).hit;
    staggered.calls = 0; staggered.sealed = true;
    auto closed = findCornerSoundPath(staggered,a,b,32);
    ok = ok && !closed.found && closed.casts <= 32 && closed.casts == staggered.calls;
    staggered.calls = 0; staggered.sealed = false;
    auto exhausted = findCornerSoundPath(staggered,a,b,3);
    ok = ok && !exhausted.found && exhausted.casts <= 3;
    std::printf("corner sound path: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
