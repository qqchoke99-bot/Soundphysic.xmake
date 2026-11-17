#include "bedrock/BedrockBlockWorld.hpp"

#include <cstdio>
#include <thread>

namespace {
struct SolidCell { int x, y, z; };
bool solid(void* raw, const std::int32_t* p) {
    const auto* c = static_cast<const SolidCell*>(raw);
    return c->x == p[0] && c->y == p[1] && c->z == p[2];
}
}

int main() {
    using namespace sprbedrock;
    int checks = 0, failures = 0;
    auto check = [&](bool ok, const char* label) {
        ++checks;
        if (!ok) { ++failures; std::fprintf(stderr, "FAIL: %s\n", label); }
    };
    SolidCell wall{3, 0, 0};
    bedrock::BedrockBlockWorld world;
    world.bind(&wall, &solid, std::this_thread::get_id(), 0.7f);
    check(world.available(), "world is available after binding region and function");
    auto hit = world.raycast({0.5, 0.5, 0.5}, {5.5, 0.5, 0.5}, nullptr);
    check(hit.hit && hit.block.x == 3, "DDA hits live solid block along ray");
    check(hit.normal.x == -1.0, "DDA returns entering face normal");
    check(world.occlusion({3, 0, 0}) == 1.0f, "solid block fully occludes in conservative adapter");
    check(world.reflectivity({3, 0, 0}) == 0.7f, "default reflectivity is clamped and returned");
    const spr::BlockPos ignored{3, 0, 0};
    check(!world.raycast({0.5, 0.5, 0.5}, {5.5, 0.5, 0.5}, &ignored).hit,
          "ignored collision block does not terminate ray");

    bool offThreadHit = true;
    std::thread worker([&] { offThreadHit = world.raycast({0.5, 0.5, 0.5}, {5.5, 0.5, 0.5}, nullptr).hit; });
    worker.join();
    check(!offThreadHit, "world query fails closed away from game thread");
    world.clear();
    check(!world.available(), "clearing adapter invalidates region");
    std::printf("Bedrock world adapter: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
