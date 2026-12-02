#include "spr/SppRoomMeasurement.hpp"
#include <cassert>
#include <cmath>
#include <limits>

using namespace sprbedrock::spr;

// Deterministic one-bounce geometry: a first hit at `distance`, with optional
// blocked return legs. Later bounce rays miss. No platform or audio device needed.
struct SyntheticWorld final : IBlockWorld {
    double distance = 4.0;
    bool blockReturn = false;
    bool available = true;
    bool queriesAvailable() const noexcept override { return available; }
    RayHit raycast(Vec3 from, Vec3 to, const BlockPos*) const noexcept override {
        if (to.lengthSquared() < 1.0e-12) {
            if (blockReturn) return {true, from, {1,0,0}, {0,0,0}};
            return {};
        }
        if (from.lengthSquared() < 1.0e-12) {
            const Vec3 dir = (to - from).normalized();
            return {true, dir * distance, dir * -1.0, {0,0,0}};
        }
        return {};
    }
    float occlusion(BlockPos) const noexcept override { return 1.0f; }
    float reflectivity(BlockPos) const noexcept override { return 1.0f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }
};

int main() {
    SyntheticWorld world;
    RaycastMeasurement base;
    base.probe.valid = true;
    base.probe.enclosure = 1.0f;
    base.probe.meanAbsorption = 0.2f;
    const auto early = measureSppRoom(world, {}, base, nullptr, 8);
    // The first leg is 4 m and the offset return leg 3.98 m. The new
    // measurement must use both legs, not the outgoing distance alone.
    assert(early.earlyVisibility == 1.0f);
    assert(std::abs(early.meanEarlyArrivalMeters - 7.98f) < 0.001f);
    assert(early.lateVisibility == 0.0f);
    DirectionalRoomAnalysis invalid{};
    invalid.valid = true;
    invalid.ceilingCoverage = std::numeric_limits<float>::quiet_NaN();
    const auto badDirection = measureSppRoom(world, {}, base, &invalid, 8);
    assert(badDirection.valid && std::isfinite(badDirection.roofCoverage) &&
           std::isfinite(badDirection.decaySeconds));
    world.available = false;
    const auto unavailable = measureSppRoom(world, {}, base, nullptr, 8);
    assert(!unavailable.valid && unavailable.rays == 0);
    world.available = true;
    const auto outOfRange = measureSppRoom(world, {1.0e20,0,0}, base, nullptr, 8);
    assert(!outOfRange.valid && outOfRange.rays == 0);
    world.blockReturn = true;
    const auto blocked = measureSppRoom(world, {}, base, nullptr, 8);
    assert(blocked.earlyVisibility == 0.0f && blocked.meanEarlyArrivalMeters == 0.0f);
    world.blockReturn = false;
    world.distance = 12.0;
    const auto late = measureSppRoom(world, {}, base, nullptr, 8);
    assert(late.earlyVisibility == 0.0f && late.meanEarlyArrivalMeters == 0.0f);
    assert(late.lateVisibility == 1.0f);
    assert(std::abs(late.meanLateArrivalMeters - 23.98f) < 0.001f);
    assert(early.meanLateArrivalMeters == 0.0f);
}
