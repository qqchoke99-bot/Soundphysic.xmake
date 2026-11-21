#include "audio/FmodSourceOcclusion.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <dlfcn.h>

namespace {
struct HitWorld final : sprbedrock::spr::IBlockWorld {
    sprbedrock::spr::RayHit raycast(sprbedrock::spr::Vec3 from,
        sprbedrock::spr::Vec3 to, const sprbedrock::spr::BlockPos*) const noexcept override {
        const auto midpoint = from + (to - from) * 0.5;
        return {true, midpoint, {0.0, 1.0, 0.0}, {0, 0, 0}};
    }
    float occlusion(sprbedrock::spr::BlockPos) const noexcept override { return 2.0f; }
    float reflectivity(sprbedrock::spr::BlockPos) const noexcept override { return 0.2f; }
    bool sturdyFace(sprbedrock::spr::BlockPos, sprbedrock::spr::Vec3) const noexcept override { return true; }
    bool water(sprbedrock::spr::BlockPos) const noexcept override { return false; }
};
// No obstruction at all: drives the occlusion 1.0 -> blocked -> 1.0 round trip.
struct ClearWorld final : sprbedrock::spr::IBlockWorld {
    sprbedrock::spr::RayHit raycast(sprbedrock::spr::Vec3,
        sprbedrock::spr::Vec3 to, const sprbedrock::spr::BlockPos*) const noexcept override {
        return {false, to, {0.0, 1.0, 0.0}, {0, 0, 0}};
    }
    float occlusion(sprbedrock::spr::BlockPos) const noexcept override { return 0.0f; }
    float reflectivity(sprbedrock::spr::BlockPos) const noexcept override { return 0.0f; }
    bool sturdyFace(sprbedrock::spr::BlockPos, sprbedrock::spr::Vec3) const noexcept override { return true; }
    bool water(sprbedrock::spr::BlockPos) const noexcept override { return false; }
};

using GetSystemFn = void* (*)();
using IsAttachedFn = bool (*)();
using ProcessFn = std::int32_t (*)(const float*, float*, unsigned int, int);

template <std::size_t N>
double meanSquare(const std::array<float, N>& samples) {
    double sum = 0.0;
    for (float v : samples) sum += static_cast<double>(v) * v;
    return sum / samples.size();
}

bool run() {
    void* library = dlopen("libfmod.so", RTLD_NOW | RTLD_LOCAL);
    if (!library) return false;
    auto getSystem = reinterpret_cast<GetSystemFn>(dlsym(library, "fakeFmodSystem"));
    auto attached = reinterpret_cast<IsAttachedFn>(dlsym(library, "fakeFmodDspAttached"));
    auto process = reinterpret_cast<ProcessFn>(dlsym(library, "fakeFmodProcess"));
    if (!getSystem || !attached || !process) { dlclose(library); return false; }

    constexpr std::uintptr_t channelToken = 0x1234;
    void* channel = reinterpret_cast<void*>(channelToken);
    // Occlusion is only applied where there is actual wall obstruction, so the
    // source is placed several blocks away: next to the listener the direct path
    // is clear and "occlusionVolume" would legitimately change nothing.
    sprbedrock::audio::FmodSourceOcclusion::attach(getSystem(), channel);
    sprbedrock::audio::FmodSourceOcclusion::setListenerPosition({0.0, 0.0, 0.0});
    sprbedrock::audio::FmodSourceOcclusion::setSourcePosition(channel, {120.0, 0.0, 0.0});
    if (!attached()) { sprbedrock::audio::FmodSourceOcclusion::stop(); dlclose(library); return false; }

    HitWorld world;
    sprbedrock::spr::SoundPhysicsConfig config;
    // Isolate Occlusion Volume from broadband material transmission; this test covers
    // only the volume control's mute/restore lifecycle.
    config.soundOcclusion = false;
    // occlusionVolume stages the depth: 0.0 mutes an obstructed source, 1.0 restores it.
    // The ramp lengths below matter because occlusion is slewed on the mixer thread
    // rather than snapped; the last block of each run is the settled one.
    config.occlusionVolume = 0.0f;
    config.occlusionLowpass = false;
    config.maxOcclusionRays = 4;
    config.environmentEvaluationRayCount = 8;
    config.environmentEvaluationRayBounces = 2;
    sprbedrock::audio::FmodSourceOcclusion::update(world, config);

    // Occlusion is slewed on the mixer thread (75-115 ms) so a single block now lands
    // mid-ramp; measure only after it settles. The fake runtime reports 48 kHz, so one
    // 512-frame block is 10.7 ms and 48 blocks is 0.51 s - ~4.5x the slowest tau.
    // 512 frames * 2 channels = 1024 floats. (The original passed 256 frames into these
    // buffers; passing 512 would be a 2x overflow and did crash during development.)
    constexpr int kSettleBlocks = 48;
    constexpr unsigned int kSettleFrames = 512;
    std::array<float, kSettleFrames * 2> input{};
    std::array<float, kSettleFrames * 2> output{};
    input.fill(0.5f);
    for (int b = 0; b < kSettleBlocks; ++b) {
        if (process(input.data(), output.data(), kSettleFrames, 2) != 0) {
            sprbedrock::audio::FmodSourceOcclusion::stop();
            dlclose(library);
            return false;
        }
    }
    const double trappedQuiet = meanSquare(output);
    const auto quietStatus = sprbedrock::audio::FmodSourceOcclusion::status();

    config.occlusionVolume = 1.0f;
    sprbedrock::audio::FmodSourceOcclusion::update(world, config);
    for (int b = 0; b < kSettleBlocks; ++b) {
        if (process(input.data(), output.data(), kSettleFrames, 2) != 0) {
            sprbedrock::audio::FmodSourceOcclusion::stop();
            dlclose(library);
            return false;
        }
    }
    const double trappedLoud = meanSquare(output);

    const auto status = sprbedrock::audio::FmodSourceOcclusion::status();
    std::fprintf(stderr,
                 "[occlusion] quiet=%g (gain=%g) loud=%g (gain=%g) blocks=%llu eval=%llu\n",
                 trappedQuiet, quietStatus.lastGain, trappedLoud, status.lastGain,
                 static_cast<unsigned long long>(status.processedBlocks),
                 static_cast<unsigned long long>(status.evaluatedSources));
    sprbedrock::audio::FmodSourceOcclusion::stop();
    const bool detached = !attached();
    dlclose(library);
    if (!(trappedQuiet < 1.0e-5 && trappedLoud > 0.05 && detached &&
          status.processedBlocks >= 4 && status.evaluatedSources > 0)) {
        std::fprintf(stderr, "occlusion volume behavior failed: quiet=%g loud=%g blocks=%llu eval=%llu\n",
                     trappedQuiet, trappedLoud,
                     static_cast<unsigned long long>(status.processedBlocks),
                     static_cast<unsigned long long>(status.evaluatedSources));
        return false;
    }
    return true;
}

// The occlusion target is published from the game thread once every 3 frames, but the
// depth itself comes from a raycast that is binary per wall: one door frame, stair, slab,
// or leaf edge entering the sightline flips a whole traversal. Ramping that over a single
// DSP block is a click. This drives one source through blocked -> clear -> blocked at the
// real 20 Hz publish rate and requires the per-sample envelope to stay continuous.
bool runSmoothness() {
    void* library = dlopen("libfmod.so", RTLD_NOW | RTLD_LOCAL);
    if (!library) return false;
    auto getSystem = reinterpret_cast<GetSystemFn>(dlsym(library, "fakeFmodSystem"));
    auto process = reinterpret_cast<ProcessFn>(dlsym(library, "fakeFmodProcess"));
    if (!getSystem || !process) { dlclose(library); return false; }

    auto* channel = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x5678));
    sprbedrock::audio::FmodSourceOcclusion::attach(getSystem(), channel);
    sprbedrock::audio::FmodSourceOcclusion::setListenerPosition({0.0, 0.0, 0.0});
    sprbedrock::audio::FmodSourceOcclusion::setSourcePosition(channel, {120.0, 0.0, 0.0});

    HitWorld blocked;
    ClearWorld clear;
    sprbedrock::spr::SoundPhysicsConfig config;
    // Must be OFF here. With occlusionVolume != 1.0f the volume gain is
    // 1 - blockedAmount*(1-occlusionVolume), which is wrapped in the occlusion module, so
    // an unobstructed source stays at bit-exact unity and the "recovered" leg of this test
    // could never be reached. The two-tone depth test above already covers the volume path.
    config.occlusionVolume = 1.0f;
    config.occlusionLowpass = true;
    config.maxOcclusionRays = 4;
    config.environmentEvaluationRayCount = 8;
    config.environmentEvaluationRayBounces = 2;

    constexpr int kBlocks = 400;            // ~4.3 s at 48 kHz, four 1 s phases
    constexpr unsigned int kBlockFrames = 512;
    std::array<float, kBlockFrames * 2> input;   // 2 channels
    std::array<float, kBlockFrames * 2> output;
    // A steady DC input makes the gain envelope directly observable as the block's level.
    input.fill(0.5f);

    double worstLevelStep = 0.0;
    double previousLevel = 0.5;             // unoccluded level before the first block
    bool sawDeepOcclusion = false;
    bool recovered = false;
    double maxLevel = 0.0;
    for (int b = 0; b < kBlocks; ++b) {
        // Publish at 20 Hz (every 5 blocks at 512/24000 = 21.3 ms) exactly as the frame
        // hook does, alternating deep occlusion and clear line of sight.
        if (b % 5 == 0) {
            // Alternate 1 s of obstruction with 1 s of clear line of sight (100 blocks
            // per cycle at 20 Hz publishes every 5 blocks).
            const bool blockedPhase = ((b / 5) / 20) % 2 == 0;
            const sprbedrock::spr::IBlockWorld& world =
                blockedPhase ? static_cast<const sprbedrock::spr::IBlockWorld&>(blocked)
                             : static_cast<const sprbedrock::spr::IBlockWorld&>(clear);
            sprbedrock::audio::FmodSourceOcclusion::update(world, config);
        }
        if (process(input.data(), output.data(), kBlockFrames, 2) != 0) {
            sprbedrock::audio::FmodSourceOcclusion::stop();
            dlclose(library);
            return false;
        }
        double level = 0.0;
        for (unsigned int f = 0; f < kBlockFrames * 2; ++f) {
            level = std::max(level, std::abs(static_cast<double>(output[f])));
        }

        maxLevel = std::max(maxLevel, level);
        if (b > 0) worstLevelStep = std::max(worstLevelStep, std::abs(level - previousLevel));
        // This configuration (lowpass on, volume unity) attenuates an obstructed source
        // to ~0.24 and passes a clear one at ~0.50, i.e. a ~6.5 dB swing.
        if (level < 0.30) sawDeepOcclusion = true;
        if (sawDeepOcclusion && level > 0.45) recovered = true;
        previousLevel = level;
    }
    sprbedrock::audio::FmodSourceOcclusion::stop();
    dlclose(library);

    std::fprintf(stderr,
                 "[occlusion-smooth] worst block-to-block level step=%.4f "
                 "(%.1f%% of the full swing) deep=%d recovered=%d\n",
                 worstLevelStep, 100.0 * worstLevelStep / 0.26,
                 sawDeepOcclusion ? 1 : 0, recovered ? 1 : 0);
    // A click is the envelope covering the whole swing inside one block. The slewed
    // implementation measures ~30% of the swing per 10.7 ms block (two back-to-back
    // tau ramps can align); the unslewed version it replaced measured 98.7% in the first
    // block after each publish, so 60% separates them with real margin either way.
    constexpr double kMaxStepFraction = 0.60;
    return sawDeepOcclusion && recovered &&
           worstLevelStep < kMaxStepFraction * 0.26;
}
}

int main() { return (run() && runSmoothness()) ? 0 : 1; }
