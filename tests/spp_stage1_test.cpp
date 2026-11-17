#include "spr/SppRoomMeasurement.hpp"
#include "bedrock/BedrockBlockWorld.hpp"
#include "bedrock/GamePosition.hpp"
#include <cassert>
#include <cstring>
#include <cstdio>
using namespace sprbedrock;
struct Room { int radius; bool ceiling; bool empty; };
bool solid(void* raw, const int32_t* p) {
    auto& r = *static_cast<Room*>(raw);
    if (r.empty) return false;
    return p[1] <= -r.radius || (r.ceiling && p[1] >= r.radius) ||
        std::abs(p[0]) >= r.radius || std::abs(p[2]) >= r.radius;
}
int main() {
    const float native[] = {1, 2, 3, 4, 5, 6};
    bedrock::GamePosition pos;
    std::memcpy(&pos, native, sizeof(pos));
    assert(pos.x == 1 && pos.y == 2 && pos.z == 3);
    bedrock::BedrockBlockWorld world;
    Room room{8,true,false};
    world.bind(&room,solid,std::this_thread::get_id(),.5f);
    const spr::Vec3 listener{.5,.5,.5};
    auto base = spr::measureEnvironment(world,listener,{});
    auto result = spr::measureSppRoom(world,listener,base);
    assert(result.valid && result.roofDetected && result.visibleReturns > 0);
    assert(result.rays <= 36 && result.decaySeconds >= 0 && result.decaySeconds <= 8);
    auto repeat = spr::measureSppRoom(world,listener,base);
    assert(result.decaySeconds == repeat.decaySeconds);
    room.radius=100;
    base=spr::measureEnvironment(world,listener,{});
    assert(base.probe.openSky > .75f);
    auto dir=spr::measureDirectionalRoom(world,listener);
    result=spr::measureSppRoom(world,listener,base,&dir);
    assert(dir.ceilingHits == 5 && dir.ceilingUnresolved == 4 &&
           dir.ceilingCoverage > .5f && result.roofDetected);
    room.empty=true;
    base=spr::measureEnvironment(world,listener,{});
    dir=spr::measureDirectionalRoom(world,listener);
    result=spr::measureSppRoom(world,listener,base,&dir);
    assert(!result.valid && !result.roofDetected && result.visibleReturns == 0);
    assert(dir.ceilingHits == 0 && dir.ceilingUnresolved == spr::DirectionalRoomAnalysis::kCeilingRays);
    assert(spr::isOpenTerrain(base.probe));
    world.clear();
    assert(!world.available());
    std::puts("SPP stage1: float ABI, enclosed room, deterministic/bounded returns, distant roof, outdoors, teardown PASS");
}
