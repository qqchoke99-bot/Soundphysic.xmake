#include "spr/RoomRayBudget.hpp"
#include <cstdio>
using namespace sprbedrock::spr;
struct World final : IBlockWorld {
    mutable unsigned count = 0;
    RayHit raycast(Vec3, Vec3, const BlockPos*) const noexcept override { ++count; return {}; }
    float occlusion(BlockPos) const noexcept override { return 1.0f; }
    float reflectivity(BlockPos) const noexcept override { return 0.75f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }
};
int main() {
    World world;
    RoomRayBudget budget(world);
    for (unsigned i = 0; i < 400; ++i) budget.raycast({}, {1,0,0}, nullptr);
    const bool before = world.count == 400 && budget.casts() == 400 &&
                        budget.remaining() == 0 && !budget.exhausted();
    budget.raycast({}, {1,0,0}, nullptr);
    const bool ok = before && world.count == 400 && budget.exhausted();
    std::printf("room ray hard limit: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
