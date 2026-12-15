// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Synthetic provider only. No real Bedrock door ABI/state is established here.
#include "bedrock/BedrockBlockWorld.hpp"
#include "spr/WetOcclusion.hpp"
#include <cstdint>
#include <cstdio>
#include <thread>
using namespace sprbedrock;
namespace {
struct World { bool open = false; bool invalid = false; };
bool solid(void*, const std::int32_t* p) {
    // Wall at x=0, with a two-block door at z=0, y=0..1.
    return p[0] == 0 && p[1] >= 0 && p[1] <= 2 && p[2] >= -1 && p[2] <= 1;
}
bool shape(void* raw, const std::int32_t* p, spr::VoxelBox* boxes,
           std::size_t capacity, std::size_t* count) {
    const auto& world = *static_cast<World*>(raw);
    if (p[0] != 0 || p[2] != 0 || p[1] < 0 || p[1] > 1 || capacity == 0) return false;
    *count = 1;
    if (world.invalid) { boxes[0] = {{-1,0,0},{1,1,1}}; return true; }
    // A closed leaf covers x=0..1/8, and an open leaf z=0..1/8.
    boxes[0] = world.open ? spr::VoxelBox{{0,0,0},{1,1,0.125}}
                          : spr::VoxelBox{{0,0,0},{0.125,1,1}};
    return true;
}
}
int main() {
    World region; bedrock::BedrockBlockWorld world;
    world.bind(&region, solid, std::this_thread::get_id(), 0.75f);
    world.setVerifiedShapeProvider(shape);
    int failures = 0;
    auto check = [&](bool b, const char* msg) { if (!b) { ++failures; std::fprintf(stderr,"FAIL: %s\n",msg); } };
    for (double y : {0.5, 1.5}) {
        world.beginQueryFrame();
        check(world.raycast({-1,y,0.5},{2,y,0.5},nullptr).hit, "closed door blocks");
        check(world.raycast({2,y,0.5},{-1,y,0.5},nullptr).hit, "closed door blocks reverse");
    }
    region.open = true; world.beginQueryFrame();
    check(!world.raycast({-1,0.5,0.5},{2,0.5,0.5},nullptr).hit, "open lower doorway clear");
    check(!world.raycast({-1,1.5,0.5},{2,1.5,0.5},nullptr).hit, "open upper doorway clear");
    check(world.raycast({-1,0.5,0.05},{2,0.5,0.05},nullptr).hit, "open door leaf still blocks");
    check(world.raycast({-1,0.5,1.5},{2,0.5,1.5},nullptr).hit, "adjacent wall remains solid");
    region.invalid = true; world.beginQueryFrame();
    check(world.raycast({-1,0.5,0.5},{2,0.5,0.5},nullptr).hit, "bad shape falls back to full cube");
    spr::AcousticResult room{}; room.evaluated = true; room.sendGain = {0.8f,0.6f,0.4f,0.2f};
    room.echoSendGain = 0.4f; room.rtEarlySendGain = 0.1f;
    auto muted = spr::occludeWetSends(room,0,0);
    check(muted.sendGain[0] == 0 && muted.echoSendGain == 0 && muted.rtEarlySendGain == 0,
          "zero wet authorization gates every return");
    world.clear();
    std::printf("synthetic partial-door adapter: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
