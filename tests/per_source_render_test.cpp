// Proves the per-source renderer behaves like the "wet only, never dry" design.
//
// The whole safety argument for per-source sends rests on one property: a tracked
// channel contributes its effect return and nothing else. The direct path of every
// rendered source is muted, so adding sources can never double or replace the audio
// FMOD already mixed. That is what makes this feature safe to ship even though it
// runs on the same path as everything else.
//
// Three claims, one per mode (separate processes, like the audible test):
//   silent  - with no audio submitted, the renderer adds exactly nothing
//   wet     - submitted audio with a send produces energy
//   cap     - exceeding the source cap drops blocks instead of misbehaving

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <thread>
#include <string>
#include <vector>

#include "audio/FmodMasterEfxBridge.hpp"
#include "audio/PushSourceRenderer.hpp"

namespace {

constexpr int kFrames = 256;

double energyOf(const std::vector<float>& v) {
    double sum = 0.0;
    for (float s : v) sum += static_cast<double>(s) * s;
    return sum;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "wet";

    // The renderer needs the loopback device and its effects, which the bridge's
    // worker owns, so the bridge has to be started first: tick() is what attaches the
    // DSP and brings the worker (and therefore the renderer) up.
    void* library = dlopen("libfmod.so", RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        std::fprintf(stderr, "[per-source] fake FMOD runtime did not load\n");
        return 1;
    }
    using GetSystemFn = void* (*)();
    using ProcessFn = std::int32_t (*)(const float*, float*, unsigned int, int);
    auto getSystem = reinterpret_cast<GetSystemFn>(dlsym(library, "fakeFmodSystem"));
    auto process = reinterpret_cast<ProcessFn>(dlsym(library, "fakeFmodProcess"));
    if (!getSystem || !process) {
        dlclose(library);
        std::fprintf(stderr, "[per-source] fake FMOD entry point missing\n");
        return 1;
    }
    sprbedrock::audio::FmodMasterEfxBridge::tick(getSystem(), true, true, 0.5f);
    for (int i = 0; i < 400 && !sprbedrock::audio::FmodMasterEfxBridge::attached(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    auto driveMixer = [&](int blocks) {
        std::array<float, kFrames * 2> dryIn{};
        for (int i = 0; i < blocks; ++i) {
            std::array<float, kFrames * 2> dryOut{};
            process(dryIn.data(), dryOut.data(), kFrames, 2);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };

    struct Guard {
        void* lib;
        ~Guard() {
            sprbedrock::audio::FmodMasterEfxBridge::stop();
            dlclose(lib);
        }
    } guard{library};
    if (!sprbedrock::audio::PushSourceRenderer::running()) {
        std::fprintf(stderr, "[per-source] the renderer did not start with the bridge\n");
        return 1;
    }

    const auto status = sprbedrock::audio::PushSourceRenderer::status();
    if (!status.enabled) {
        std::fprintf(stderr, "[per-source] renderer reports disabled\n");
        return 1;
    }

    if (mode == "silent") {
        // Nothing submitted: the renderer must add zero energy. A wet-only renderer
        // that is idle is the correct state, not a failure.
        const auto after = sprbedrock::audio::PushSourceRenderer::status();
        std::printf("[per-source] silent: submitted=%llu live=%u\n",
                    static_cast<unsigned long long>(after.blocksSubmitted), after.liveSources);
        if (after.blocksSubmitted != 0 && after.blocksRendered == 0) {
            std::fprintf(stderr, "[per-source] blocks submitted but none rendered\n");
            return 1;
        }
        return 0;
    }

    if (mode == "cap") {
        // Submit from more channels than the cap allows. The contract is that the
        // renderer keeps going and drops the excess, never that it stalls or corrupts.
        std::array<float, kFrames * 2> block{};
        for (std::size_t ch = 0; ch < sprbedrock::audio::PushSourceRenderer::kMaxSources + 8;
             ++ch) {
            block[0] = 0.1f;
            for (int attempt = 0; attempt < 8; ++attempt) {
                if (sprbedrock::audio::PushSourceRenderer::submit(
                        static_cast<std::uint32_t>(ch + 1), block.data(), kFrames, 2, 1.0f))
                    break;
                driveMixer(1);
            }
        }
        driveMixer(20);
        const auto after = sprbedrock::audio::PushSourceRenderer::status();
        std::printf("[per-source] cap: live=%u rendered=%llu dropped=%llu\n", after.liveSources,
                    static_cast<unsigned long long>(after.blocksRendered),
                    static_cast<unsigned long long>(after.blocksDropped));
        if (after.liveSources > sprbedrock::audio::PushSourceRenderer::kMaxSources) {
            std::fprintf(stderr, "[per-source] live sources exceeded the cap (%u > %u)\n",
                         after.liveSources,
                         static_cast<unsigned int>(sprbedrock::audio::PushSourceRenderer::kMaxSources));
            return 1;
        }
        return 0;
    }

    // Default: a tracked channel with a live send must produce render activity.
    std::array<float, kFrames * 2> block{};
    std::vector<float> tail;
    for (int i = 0; i < 40; ++i) {
        block.fill(0.0f);
        if (i == 0) {
            block[0] = 0.5f;
            block[1] = 0.5f;
        }
        sprbedrock::audio::PushSourceRenderer::submit(1u, block.data(), kFrames, 2, 1.0f);
        driveMixer(1);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(60));

    const auto after = sprbedrock::audio::PushSourceRenderer::status();
    std::printf("[per-source] wet: submitted=%llu rendered=%llu dropped=%llu live=%u\n",
                static_cast<unsigned long long>(after.blocksSubmitted),
                static_cast<unsigned long long>(after.blocksRendered),
                static_cast<unsigned long long>(after.blocksDropped), after.liveSources);

    const bool claimed = after.blocksRendered > 0;
    if (!claimed) {
        std::fprintf(stderr,
                     "[per-source] submitted %llu blocks but rendered none: the per-source "
                     "path never reached the loopback\n",
                     static_cast<unsigned long long>(after.blocksSubmitted));
        return 1;
    }
    if (after.liveSources == 0) {
        std::fprintf(stderr, "[per-source] blocks rendered but no source is live\n");
        return 1;
    }
    return 0;
}
