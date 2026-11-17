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
using GetSystemFn = void* (*)();
using IsAttachedFn = bool (*)();
using ProcessFn = std::int32_t (*)(const float*, float*, unsigned int, int);

double meanSquare(const std::array<float, 512>& samples) {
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
    config.occlusionVolume = 0.0f;
    config.occlusionLowpass = false;
    config.maxOcclusionRays = 4;
    config.environmentEvaluationRayCount = 8;
    config.environmentEvaluationRayBounces = 2;
    sprbedrock::audio::FmodSourceOcclusion::update(world, config);

    std::array<float, 512> input{};
    std::array<float, 512> output{};
    input.fill(0.5f);
    if (process(input.data(), output.data(), 256, 2) != 0) return false; // smooth transition
    if (process(input.data(), output.data(), 256, 2) != 0) return false;
    const double trappedQuiet = meanSquare(output);
    const auto quietStatus = sprbedrock::audio::FmodSourceOcclusion::status();

    config.occlusionVolume = 1.0f;
    sprbedrock::audio::FmodSourceOcclusion::update(world, config);
    if (process(input.data(), output.data(), 256, 2) != 0) return false; // smooth transition
    if (process(input.data(), output.data(), 256, 2) != 0) return false;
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
}

int main() { return run() ? 0 : 1; }
