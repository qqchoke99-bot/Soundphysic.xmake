#include "spr/PermeationProbe.hpp"
#include "bedrock/BedrockBlockWorld.hpp"
#include <cassert>
#include <cmath>
#include <thread>
#include <limits>
using namespace sprbedrock;

static bool wall(void*, const int32_t* p) { return p[0] == 2 || p[0] == 3; }
int main() {
    bedrock::BedrockBlockWorld world;
    int context = 0;
    world.bind(&context, wall, std::this_thread::get_id(), .5f);
    auto forward = spr::measureVoxelPermeation(world, {.5,.5,.5}, {5.5,.5,.5});
    auto backward = spr::measureVoxelPermeation(world, {5.5,.5,.5}, {.5,.5,.5});
    assert(forward.complete && backward.complete);
    const auto transmission = spr::estimatePermeationTransmission(forward);
    assert(transmission.valid && transmission.gain >= 0.0f && transmission.gain < 1.0f);
    assert(std::abs(forward.solidDistance - 2.0) < .001);
    assert(std::abs(backward.solidDistance - 2.0) < .001);
    // Experimental integration must never reduce obstruction or increase gain.
    spr::SoundPhysicsConfig config;
    config.strictOcclusion = true;
    spr::SoundInput input;
    input.source = {.5,.5,.5};
    input.listener = {5.5,.5,.5};
    const auto original = spr::AcousticEvaluator::evaluateDirectOcclusion(
        world, config, input, {});
    config.experimentalPermeation = true;
    const auto experimental = spr::AcousticEvaluator::evaluateDirectOcclusion(
        world, config, input, {});
    assert(original.evaluated && experimental.evaluated && original.occlusion > 0.0);
    assert(experimental.occlusion >= original.occlusion);
    assert(experimental.directGain <= original.directGain);
    // Phase 2 raised the per-source permeation cap from 8 to 16 casts so
    // up-to-16-block terrain thickness can complete; the probe may charge
    // at most that many extra casts to the evaluator's ray count.
    assert(experimental.rayCount > original.rayCount &&
           experimental.rayCount <= original.rayCount + 16);
    auto limited = spr::measureVoxelPermeation(world, {.5,.5,.5}, {5.5,.5,.5}, 1);
    assert(!limited.complete);
    assert(!spr::estimatePermeationTransmission(limited).valid);
    auto endingInside = spr::measureVoxelPermeation(world, {.5,.5,.5}, {2.5,.5,.5});
    assert(endingInside.complete && std::abs(endingInside.solidDistance - .5) < .001);
    auto startingInside = spr::measureVoxelPermeation(world, {2.5,.5,.5}, {5.5,.5,.5});
    assert(startingInside.complete && std::abs(startingInside.solidDistance - 1.5) < .001);
    auto clear = spr::measureVoxelPermeation(world, {.5,.5,.5}, {1.5,.5,.5});
    assert(clear.complete && clear.solidDistance == 0.0);
    assert(spr::estimatePermeationTransmission(clear, 0.0f).gain == 1.0f);
    assert(!spr::estimatePermeationTransmission(clear, 1.1f).valid);
    auto diagonal = spr::measureVoxelPermeation(world, {.5,.5,.5}, {5.5,.5,5.5});
    assert(diagonal.complete && std::abs(diagonal.solidDistance - 2.0 * std::sqrt(2.0)) < .001);
    assert(!spr::measureVoxelPermeation(world, {.5,.5,.5}, {300.5,.5,.5}).complete);
    assert(!spr::measureVoxelPermeation(world, {.5,.5,.5}, {5.5,.5,.5}, 0).complete);
    assert(!spr::measureVoxelPermeation(world, {std::numeric_limits<double>::quiet_NaN(),0,0},
                                          {5.5,.5,.5}).complete);
    bool otherThreadComplete = true;
    std::thread other([&] { otherThreadComplete =
        spr::measureVoxelPermeation(world, {.5,.5,.5}, {5.5,.5,.5}).complete; });
    other.join();
    assert(!otherThreadComplete);
    world.clear();
    assert(!spr::measureVoxelPermeation(world, {.5,.5,.5}, {5.5,.5,.5}).complete);
}
