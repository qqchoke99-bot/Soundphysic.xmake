// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Synthetic oracle only: this does not exercise a Bedrock shape ABI.
#include "bedrock/BedrockBlockWorld.hpp"
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <thread>

namespace {
using namespace sprbedrock;
struct Cell { int x, y, z; spr::VoxelBox box; };
struct World { std::array<Cell, 7> cells; };
const Cell* find(void* raw, const std::int32_t* p) {
    for (const auto& c : static_cast<World*>(raw)->cells)
        if (c.x == p[0] && c.y == p[1] && c.z == p[2]) return &c;
    return nullptr;
}
bool solid(void* raw, const std::int32_t* p) { return find(raw,p) != nullptr; }
bool shapes(void* raw, const std::int32_t* p, spr::VoxelBox* boxes,
            std::size_t capacity, std::size_t* count) {
    const auto* c = find(raw,p);
    if (!c || capacity < 1) return false;
    boxes[0] = c->box; *count = 1; return true;
}
}
int main() {
    using namespace sprbedrock;
    World fixture{{{{-3,0,-2,{{0,0,0},{1,.5,1}}},
                    {-1,1,0,{{.1,0,0},{.3,1,1}}},
                    {0,0,0,{{0,0,.7},{1,1,.9}}},
                    {1,-1,2,{{0,0,0},{.5,1,.5}}},
                    {2,0,1,{{.25,.25,.25},{.75,.75,.75}}},
                    {3,1,-1,{{0,0,0},{1,1,1}}},
                    {0,-2,-3,{{0,.8,0},{1,1,1}}}}}};
    bedrock::BedrockBlockWorld world;
    world.bind(&fixture, &solid, std::this_thread::get_id(), .75f);
    world.setVerifiedShapeProvider(&shapes);
    std::mt19937 gen(0x2662);
    std::uniform_real_distribution<double> coord(-4.9,4.9);
    for (int n=0; n<10000; ++n) {
        const spr::Vec3 a{coord(gen),coord(gen)*.5,coord(gen)};
        const spr::Vec3 b{coord(gen),coord(gen)*.5,coord(gen)};
        double nearest = std::numeric_limits<double>::infinity();
        const Cell* expected = nullptr;
        for (const auto& c : fixture.cells) {
            const spr::Vec3 offset{double(c.x),double(c.y),double(c.z)};
            auto hit = spr::intersectVoxelBox(a,b,{c.box.min+offset,c.box.max+offset});
            if (hit.hit && hit.fraction < nearest) { nearest=hit.fraction; expected=&c; }
        }
        const auto actual=world.raycast(a,b,nullptr);
        const auto expectedPoint = a + (b-a)*nearest;
        if (actual.hit != (expected != nullptr) ||
            (expected && (actual.block.x != expected->x || actual.block.y != expected->y ||
                          actual.block.z != expected->z ||
                          (actual.point-expectedPoint).lengthSquared() > 1e-12))) {
            std::fprintf(stderr,"shape DDA differential mismatch at case %d\n", n);
            return 1;
        }
    }
    std::puts("shape DDA differential: 10000 synthetic rays passed");
}
