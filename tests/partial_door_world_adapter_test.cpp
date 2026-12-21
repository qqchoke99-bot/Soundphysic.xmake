// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Synthetic provider only. No real Bedrock door ABI/state is established here.
#include "bedrock/BedrockBlockWorld.hpp"
#include "spr/WetOcclusion.hpp"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
using namespace sprbedrock;
namespace {
struct World { bool open = false; bool invalid = false; };
bool solid(void*, const std::int32_t* p) {
    // Wall at x=0 with a two-block doorway at z=0, y=0..1. Door cells are
    // non-solid exactly like the real game (device log: solidAt(door)=false);
    // their closed state comes from the shape provider alone.
    return p[0] == 0 && p[1] >= 0 && p[1] <= 2 && p[2] >= -1 && p[2] <= 1 &&
           !(p[2] == 0 && p[1] <= 1);
}
bool identity(void*, const std::int32_t* p, char* out, std::size_t n) {
    // Door cells report a vanilla wooden-door id; everything else stays unknown.
    if (!(p[0] == 0 && p[2] == 0 && p[1] >= 0 && p[1] <= 1)) return false;
    constexpr char kDoor[] = "minecraft:wooden_door";
    if (n <= sizeof(kDoor)) return false;
    std::memcpy(out, kDoor, sizeof(kDoor));
    return true;
}
bool shape(void* raw, const std::int32_t* p, spr::VoxelBox* boxes,
           std::size_t capacity, std::size_t* count) {
    const auto& world = *static_cast<World*>(raw);
    if (p[0] != 0 || p[2] != 0 || capacity == 0) return false;
    if (world.invalid) {
        // Corrupt collector output at the solid wall cell above the door: the
        // raycast must reject it and fall back to the full cube.
        if (p[1] != 2) return false;
        *count = 1;
        boxes[0] = {{-1,0,0},{1,1,1}};
        return true;
    }
    if (p[1] < 0 || p[1] > 1) return false;
    *count = 1;
    // A closed leaf covers x=0..1/8, and an open leaf z=0..1/8.
    boxes[0] = world.open ? spr::VoxelBox{{0,0,0},{1,1,0.125}}
                          : spr::VoxelBox{{0,0,0},{0.125,1,1}};
    return true;
}
}
int main() {
    World region; bedrock::BedrockBlockWorld world;
    world.bind(&region, solid, std::this_thread::get_id(), 0.75f, identity);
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
    check(world.raycast({-1,2.5,0.5},{2,2.5,0.5},nullptr).hit, "bad shape falls back to full cube");

    // Door seal material: a ray hit on the door panel must read full absorption,
    // the struck face decides `sealed` (broad face seals so the leak factor is
    // skipped; a clipped thin edge keeps it), and the reverb query path
    // acousticsAt() must keep the pre-existing empty profile.
    region.invalid = false; region.open = false; world.beginQueryFrame();
    const auto closedDoor = world.acousticsAtRayHit({0,0,0}, {-1,0.5,0.5}, {2,0.5,0.5});
    check(closedDoor.absorption == 1.0f && closedDoor.sealed,
          "closed door ray hit reads full sealed absorption");
    const auto reverbSide = world.acousticsAt({0,0,0});
    check(reverbSide.absorption == 0.0f && reverbSide.reflectivity == 0.0f &&
              !reverbSide.sealed,
          "reverb query keeps the empty door profile (no ray-hit seal branch)");
    region.open = true; world.beginQueryFrame();
    const auto edgeDoor = world.acousticsAtRayHit({0,0,0}, {-1,0.5,0.05}, {2,0.5,0.05});
    check(edgeDoor.absorption == 1.0f && !edgeDoor.sealed,
          "open door edge hit keeps the non-full-block leak factor");
    spr::AcousticResult room{}; room.evaluated = true; room.sendGain = {0.8f,0.6f,0.4f,0.2f};
    room.echoSendGain = 0.4f; room.rtEarlySendGain = 0.1f;
    auto muted = spr::occludeWetSends(room,0,0);
    check(muted.sendGain[0] == 0 && muted.echoSendGain == 0 && muted.rtEarlySendGain == 0,
          "zero wet authorization gates every return");

    // sturdyFace door rule (trapdoor fix): a closed panel is structural
    // along the passage - room enclosure and lid detection must see it as a
    // wall; an open leaf is not; non-door cells keep the plain solidAt
    // answer.
    region.invalid = false; region.open = false; world.beginQueryFrame();
    check(world.sturdyFace({0,0,0}, {1,0,0}),
          "closed door face is sturdy along the passage");
    region.open = true; world.beginQueryFrame();
    check(!world.sturdyFace({0,0,0}, {1,0,0}),
          "open door face is not sturdy along the passage");
    check(world.sturdyFace({0,2,0}, {1,0,0}),
          "non-door solid wall keeps the solidAt answer");
    world.clear();
    std::printf("synthetic partial-door adapter: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
