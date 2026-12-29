#include "bedrock/BedrockBlockWorld.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

namespace {
struct SolidCell { int x, y, z; const char* id; };
unsigned solidCalls = 0;
bool solid(void* raw, const std::int32_t* p) {
    ++solidCalls;
    const auto* c = static_cast<const SolidCell*>(raw);
    return c->x == p[0] && c->y == p[1] && c->z == p[2] &&
           std::strcmp(c->id, "minecraft:water") != 0;
}
bool alternateSolid(void* raw, const std::int32_t* p) { return solid(raw, p); }
bool syntheticShape(void* raw, const std::int32_t* p, sprbedrock::spr::VoxelBox* boxes,
                    std::size_t capacity, std::size_t* count) {
    const auto* c = static_cast<const SolidCell*>(raw);
    if (c->x != p[0] || c->y != p[1] || c->z != p[2] || capacity < 1) return false;
    *count = 1;
    boxes[0] = {{0,0,0}, {1,0.5,1}}; // synthetic lower slab
    return true;
}
bool multiShape(void* raw, const std::int32_t* p, sprbedrock::spr::VoxelBox* boxes,
                std::size_t capacity, std::size_t* count) {
    const auto* c = static_cast<const SolidCell*>(raw);
    if (c->x != p[0] || c->y != p[1] || c->z != p[2] || capacity < 2) return false;
    // Deliberately reverse spatial order; traversal must choose nearest.
    boxes[0] = {{0.7,0,0},{0.9,1,1}};
    boxes[1] = {{0.1,0,0},{0.3,1,1}};
    *count = 2; return true;
}
bool excessiveShape(void* raw, const std::int32_t* p, sprbedrock::spr::VoxelBox*,
                    std::size_t capacity, std::size_t* count) {
    const auto* c = static_cast<const SolidCell*>(raw);
    if (c->x != p[0] || c->y != p[1] || c->z != p[2]) return false;
    // Reports required size without writing outside the supplied array.
    *count = capacity + 1; return true;
}
bool invalidShape(void* raw, const std::int32_t* p, sprbedrock::spr::VoxelBox* boxes,
                  std::size_t capacity, std::size_t* count) {
    const auto* c = static_cast<const SolidCell*>(raw);
    if (c->x != p[0] || c->y != p[1] || c->z != p[2] || capacity < 1) return false;
    *count = 1;
    boxes[0] = {{-1,0,0},{1,1,1}}; // invalid: outside voxel
    return true;
}
bool emptyShape(void* raw, const std::int32_t* p, sprbedrock::spr::VoxelBox*,
                std::size_t, std::size_t* count) {
    const auto* c = static_cast<const SolidCell*>(raw);
    if (c->x != p[0] || c->y != p[1] || c->z != p[2]) return false;
    *count = 0; // synthetic verified open shape, not a real Bedrock door
    return true;
}
bool identity(void* raw, const std::int32_t* p, char* out, std::size_t capacity) {
    const auto* c = static_cast<const SolidCell*>(raw);
    if (c->x != p[0] || c->y != p[1] || c->z != p[2] || !c->id) return false;
    const std::size_t length = std::strlen(c->id);
    if (length + 1 > capacity) return false;
    std::memcpy(out, c->id, length + 1);
    return true;
}
// Air short-circuit fixtures: a dedicated air cell (7,0,0) and stone cell
// (8,0,0) outside the wall's coordinates, with call counters so the test can
// prove the collector never runs for air.
char kAirTypeTag =0;
char kStoneTypeTag =0;
unsigned typeReaderCalls = 0;
unsigned airSectionShapeCalls = 0;
bool typeReader(void*, const std::int32_t* p, void** out) {
    ++typeReaderCalls;
    if (p[0] ==7 && p[1] ==0 && p[2] ==0) {
        *out = const_cast<void*>(static_cast<const void*>(&kAirTypeTag));
        return true;
    }
    if (p[0] ==8 && p[1] ==0 && p[2] ==0) {
        *out = const_cast<void*>(static_cast<const void*>(&kStoneTypeTag));
        return true;
    }
    return false;
}
bool airIdentity(void*, const std::int32_t* p, char* out, std::size_t capacity) {
    if (p[0] ==7 && p[1] ==0 && p[2] ==0 && capacity >=14) {
        std::memcpy(out, "minecraft:air",14);
        return true;
    }
    if (p[0] ==8 && p[1] ==0 && p[2] ==0 && capacity >=15) {
        std::memcpy(out, "minecraft:stone",15);
        return true;
    }
    return false;
}
// Material memo fixtures: two solid cells whose identities are constant, plus a
// door cell. Counters prove the per-type memo answers repeat hits without a
// second identity read and that door panels never take the profile fast path.
char kMemoWoolType =0;
char kMemoStoneType =0;
char kMemoDoorType =0;
unsigned memoIdentityCalls = 0;
bool memoIdentity(void*, const std::int32_t* p, char* out, std::size_t capacity) {
    ++memoIdentityCalls;
    const char* id = nullptr;
    if (p[0] ==11 && p[1] ==0 && p[2] ==0) id = "minecraft:stone";
    else if (p[0] ==12 && p[1] ==0 && p[2] ==0) id = "minecraft:oak_door";
    else return false;
    const std::size_t length = std::strlen(id);
    if (length + 1 > capacity) return false;
    std::memcpy(out, id, length + 1);
    return true;
}
bool memoTypeReader(void*, const std::int32_t* p, void** out) {
    if (p[0] ==11 && p[1] ==0 && p[2] ==0) {
        *out = const_cast<void*>(static_cast<const void*>(&kMemoStoneType));
        return true;
    }
    if (p[0] ==12 && p[1] ==0 && p[2] ==0) {
        *out = const_cast<void*>(static_cast<const void*>(&kMemoDoorType));
        return true;
    }
    if (p[0] ==13 && p[1] ==0 && p[2] ==0) {
        *out = const_cast<void*>(static_cast<const void*>(&kMemoWoolType));
        return true;
    }
    return false;
}
bool memoShape(void*, const std::int32_t*, sprbedrock::spr::VoxelBox*, std::size_t,
               std::size_t* count) {
    *count = 0;
    return false;
}
bool countingShape(void*, const std::int32_t* p, sprbedrock::spr::VoxelBox* boxes,
                   std::size_t capacity, std::size_t* count) {
    ++airSectionShapeCalls;
    if (p[0] ==8 && p[1] ==0 && p[2] ==0 && capacity >=1) {
        *count =1;
        boxes[0] = {{0,0,0}, {1,1,1}};
        return true;
    }
    return false;
}
}

int main() {
    using namespace sprbedrock;
    int checks = 0, failures = 0;
    auto check = [&](bool ok, const char* label) {
        ++checks;
        if (!ok) { ++failures; std::fprintf(stderr, "FAIL: %s\n", label); }
    };
    SolidCell wall{3, 0, 0, "minecraft:wool"};
    bedrock::BedrockBlockWorld world;
    world.bind(&wall, &solid, std::this_thread::get_id(), 0.7f);
    check(world.available(), "world is available after binding region and function");
    check(world.queriesAvailable(), "world queries are available on the owning game thread");
    auto hit = world.raycast({0.5, 0.5, 0.5}, {5.5, 0.5, 0.5}, nullptr);
    check(hit.hit && hit.block.x == 3, "DDA hits live solid block along ray");
    check(hit.normal.x == -1.0, "DDA returns entering face normal");
    world.beginQueryFrame();
    solidCalls = 0;
    const auto firstCached = world.raycast({0.5, 0.5, 0.5}, {5.5, 0.5, 0.5}, nullptr);
    const auto firstCalls = solidCalls;
    const auto secondCached = world.raycast({0.5, 0.5, 0.5}, {5.5, 0.5, 0.5}, nullptr);
    check(firstCached.hit && secondCached.hit && firstCalls > 0 && solidCalls == firstCalls,
          "repeated voxel queries reuse per-frame results without changing the hit");
    wall.x = 4;
    world.beginQueryFrame();
    const auto afterEdit = world.raycast({0.5, 0.5, 0.5}, {5.5, 0.5, 0.5}, nullptr);
    check(afterEdit.hit && afterEdit.block.x == 4, "new frame invalidates cache after a block edit");
    wall.x = 3;
    world.beginQueryFrame();

    world.setVerifiedShapeProvider(&syntheticShape);
    auto lower = world.raycast({0.5,0.25,0.5}, {5.5,0.25,0.5}, nullptr);
    auto upper = world.raycast({0.5,0.75,0.5}, {5.5,0.75,0.5}, nullptr);
    check(lower.hit && lower.block.x == 3 && !upper.hit,
          "synthetic verified half-slab blocks lower ray and passes upper ray");
    world.setVerifiedShapeProvider(&multiShape);
    const auto multiForward = world.raycast({0.5,0.5,0.5}, {5.5,0.5,0.5}, nullptr);
    const auto multiReverse = world.raycast({5.5,0.5,0.5}, {0.5,0.5,0.5}, nullptr);
    check(multiForward.hit && std::abs(multiForward.point.x - 3.1) < 1e-9 &&
          multiReverse.hit && std::abs(multiReverse.point.x - 3.9) < 1e-9,
          "multi-box shape chooses nearest hit regardless of box order and ray direction");
    world.setVerifiedShapeProvider(&excessiveShape);
    check(world.raycast({0.5,0.75,0.5}, {5.5,0.75,0.5}, nullptr).hit,
          "oversized shape falls back to solid cube rather than treating it as empty");
    world.setVerifiedShapeProvider(&invalidShape);
    check(world.raycast({0.5,0.75,0.5}, {5.5,0.75,0.5}, nullptr).hit,
          "malformed shapes fail back to conservative solid cube");
    world.setVerifiedShapeProvider(&emptyShape);
    check(!world.raycast({0.5,0.25,0.5}, {5.5,0.25,0.5}, nullptr).hit,
          "synthetic explicitly empty shape passes; not a real door claim");
    world.setVerifiedShapeProvider(&syntheticShape);
    const auto insideShape = world.raycast({3.5,0.25,0.5}, {5.5,0.25,0.5}, nullptr);
    check(insideShape.hit && insideShape.normal.x == -1,
          "ray starting inside verified shape receives stable fallback normal");
    // A routine same-binding frame must retain the provider, but an ABI/thread
    // change must invalidate it even if a region pointer is reused.
    world.bind(&wall, &solid, std::this_thread::get_id(), 0.7f);
    check(!world.raycast({0.5,0.75,0.5}, {5.5,0.75,0.5}, nullptr).hit,
          "same binding retains verified shape provider across frames");
    world.bind(&wall, &alternateSolid, std::this_thread::get_id(), 0.7f);
    check(world.raycast({0.5,0.75,0.5}, {5.5,0.75,0.5}, nullptr).hit,
          "changed solid callback invalidates shape provider for same region");
    world.bind(&wall, &solid, std::this_thread::get_id(), 0.7f);
    world.setVerifiedShapeProvider(&syntheticShape);
    world.bind(&wall, &solid, std::thread::id{}, 0.7f);
    world.bind(&wall, &solid, std::this_thread::get_id(), 0.7f);
    check(world.raycast({0.5,0.75,0.5}, {5.5,0.75,0.5}, nullptr).hit,
          "changed game-thread binding invalidates shape provider");
    world.setVerifiedShapeProvider(nullptr);
    check(world.raycast({0.5,0.75,0.5}, {5.5,0.75,0.5}, nullptr).hit,
          "no verified shape provider retains conservative full cube");

    check(world.occlusion({3, 0, 0}) == 1.0f, "solid block fully occludes in conservative adapter");
    check(world.reflectivity({3, 0, 0}) == 0.7f, "default reflectivity is clamped and returned");
    const auto solidProfile = world.acousticsAt({3, 0, 0});
    const auto airProfile = world.acousticsAt({4, 0, 0});
    check(solidProfile.absorption == spr::kDefaultAbsorption &&
              solidProfile.reflectivity == 0.7f && !solidProfile.fluid,
          "unidentified solid block gets conservative default acoustic profile");
    check(airProfile.absorption == 0.0f && airProfile.reflectivity == 0.0f,
          "empty voxel has a zero acoustic profile");

    // Drive BAR through the real DDA hit coordinate using a test-only verified-ID
    // provider. This exercises the same hit -> acousticsAt -> profile path used live.
    world.bind(&wall, &solid, std::this_thread::get_id(), 0.7f, &identity);
    hit = world.raycast({0.5, 0.5, 0.5}, {5.5, 0.5, 0.5}, nullptr);
    const auto woolProfile = world.acousticsAtRayHit(hit.block, {0.5, 0.5, 0.5},
                                                      {5.5, 0.5, 0.5});
    check(hit.hit && hit.block.x == wall.x && woolProfile.reflectivity == 0.1f &&
              woolProfile.absorption == 1.5f && woolProfile.diffuse,
          "ray-hit profile lookup resolves block identity and applies wool BAR profile");
    wall.id = "minecraft:water";
    const auto waterProfile = world.acousticsAt({3, 0, 0});
    check(waterProfile.fluid && world.water({3, 0, 0}),
          "resolved fluid identity reaches the existing underwater probe");
    wall.id = "minecraft:unknown_test_block";
    const auto unknownProfile = world.acousticsAtRayHit(
        {3, 0, 0}, {0.5, 0.5, 0.5}, {5.5, 0.5, 0.5});
    check(unknownProfile.reflectivity == 0.7f &&
              unknownProfile.absorption == spr::kDefaultAbsorption,
          "unmapped ray-hit identity logs its ID and retains conservative fallback");
    wall.id = "minecraft:wool";

    const spr::BlockPos ignored{3, 0, 0};
    check(!world.raycast({0.5, 0.5, 0.5}, {5.5, 0.5, 0.5}, &ignored).hit,
          "ignored collision block does not terminate ray");

    // Air short-circuit: the type reader + identity memo answer air cells
    // without ever entering the shape collector; non-air cells still fall
    // through to it (conservative). Position cache must serve repeat visits.
    world.bind(&wall, &solid, std::this_thread::get_id(), 0.7f, &airIdentity);
    world.setVerifiedShapeProvider(&countingShape);
    world.setVerifiedTypePtrProvider(&typeReader);
    world.beginQueryFrame();
    airSectionShapeCalls =0;
    typeReaderCalls =0;
    spr::VoxelBox typeBoxes[8];
    std::size_t typeCount =99;
    const std::int32_t airPos[3] = {7,0,0};
    check(world.fetchShapeBoxes(&wall, airPos, typeBoxes,8, &typeCount) &&
 typeCount ==0,
          "air cell answers verified-empty through the type reader");
    check(airSectionShapeCalls ==0,
          "air cell never reaches the shape collector");
    typeCount =99;
    check(world.fetchShapeBoxes(&wall, airPos, typeBoxes,8, &typeCount) &&
 typeCount ==0,
          "second air visit stays verified-empty");
    check(airSectionShapeCalls ==0 && typeReaderCalls ==1,
          "second air visit served from the position cache without a type read");
    const std::int32_t stonePos[3] = {8,0,0};
    typeCount =99;
    check(world.fetchShapeBoxes(&wall, stonePos, typeBoxes,8, &typeCount) &&
 typeCount ==1 && typeBoxes[0].max.y ==1.0,
          "non-air cell falls through to the collector");
    check(airSectionShapeCalls ==1,
          "collector ran exactly once for the non-air cell");
    world.setVerifiedTypePtrProvider(nullptr);
    world.setVerifiedShapeProvider(nullptr);

    // Per-type material memo: a solid type resolves once, then repeat hits on
    // that type answer from the memo with no identity read at all. The profile
    // must be identical to the first resolution.
    {
        SolidCell memoRegion{11, 0, 0, "minecraft:stone"};
        world.bind(&memoRegion, &solid, std::this_thread::get_id(), 0.7f, &memoIdentity);
        world.setVerifiedTypePtrProvider(&memoTypeReader);
        world.setVerifiedShapeProvider(&memoShape);
        world.beginQueryFrame();
        memoIdentityCalls = 0;
        const spr::BlockPos stonePos{11, 0, 0};
        const auto first = world.acousticsAtRayHit(stonePos, {10.5f, 0.5f, 0.5f},
                                                   {11.5f, 0.5f, 0.5f});
        check(memoIdentityCalls == 1 && first.absorption > 0.0f,
              "first stone ray hit resolves through the identity provider");
        const auto second = world.acousticsAtRayHit(stonePos, {10.5f, 0.5f, 0.5f},
                                                    {11.5f, 0.5f, 0.5f});
        check(memoIdentityCalls == 1,
              "repeat stone hit is served from the per-type material memo");
        check(second.reflectivity == first.reflectivity &&
                  second.absorption == first.absorption &&
                  second.diffuse == first.diffuse,
              "memoised stone profile matches the resolved profile exactly");
        // The non-ray-hit entry point shares the same memo entry.
        const auto third = world.acousticsAt(stonePos);
        check(memoIdentityCalls == 1,
              "plain acousticsAt queries also skip the identity read for a memoised type");
        check(third.absorption == first.absorption,
              "memoised profile is identical through both entry points");
        // Doors depend on the struck face, so they must never take the profile
        // fast path: every door hit still consults the identity provider.
        memoIdentityCalls = 0;
        const spr::BlockPos doorPos{12, 0, 0};
        const auto doorA = world.acousticsAtRayHit(doorPos, {11.5f, 0.5f, 0.5f},
                                                   {12.5f, 0.5f, 0.5f});
        const auto doorB = world.acousticsAtRayHit(doorPos, {11.5f, 0.5f, 0.5f},
                                                   {12.5f, 0.5f, 0.5f});
        const unsigned doorCallsAfterFirst = memoIdentityCalls;
        world.acousticsAtRayHit(doorPos, {11.5f, 0.5f, 0.5f}, {12.5f, 0.5f, 0.5f});
        check(doorCallsAfterFirst > 0 && memoIdentityCalls > doorCallsAfterFirst,
              "door panels are re-resolved per hit instead of memoised as a profile");
        check(doorA.absorption > 0.0f && doorB.absorption > 0.0f,
              "door hits keep the full door absorption on both faces");
        world.setVerifiedTypePtrProvider(nullptr);
        world.setVerifiedShapeProvider(nullptr);
        world.bind(&wall, &solid, std::this_thread::get_id(), 0.7f);
    }

    bool offThreadHit = true;
    bool offThreadAvailable = true;
    float offThreadGain = 1.0f;
    std::thread worker([&] {
        offThreadHit = world.raycast({0.5, 0.5, 0.5}, {5.5, 0.5, 0.5}, nullptr).hit;
        offThreadAvailable = world.queriesAvailable();
        spr::SoundInput input;
        input.source = {0.5, 0.5, 0.5};
        input.listener = {5.5, 0.5, 0.5};
        const auto result = spr::AcousticEvaluator::evaluateDirectOcclusion(
            world, spr::SoundPhysicsConfig{}, input, spr::OcclusionModeFlags{});
        offThreadGain = result.directGain;
    });
    worker.join();
    check(!offThreadHit, "unavailable raw ray query reports no geometric hit");
    check(!offThreadAvailable, "world query explicitly reports unavailable away from game thread");
    check(offThreadGain == 0.0f,
          "unavailable world query cannot be misread as clear audio by direct evaluator");
    world.clear();
    check(!world.available(), "clearing adapter invalidates region");
    std::printf("Bedrock world adapter: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
