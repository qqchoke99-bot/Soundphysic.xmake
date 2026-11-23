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
    std::printf("corner sound path: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
