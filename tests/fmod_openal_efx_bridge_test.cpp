#include "audio/FmodMasterEfxBridge.hpp"
#include "audio/FmodSourceTap.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <dlfcn.h>
#include <thread>
#include <vector>

namespace {
using GetSystemFn = void* (*)();
using IsAttachedFn = bool (*)();
using ProcessFn = std::int32_t (*)(const float*, float*, unsigned int, int);
using OutputChannelsFn = int (*)();

bool run() {
    void* library = dlopen("libfmod.so", RTLD_NOW | RTLD_LOCAL);
    if (!library) { std::fprintf(stderr, "fake FMOD test runtime did not load\n"); return false; }
    auto getSystem = reinterpret_cast<GetSystemFn>(dlsym(library, "fakeFmodSystem"));
    auto isAttached = reinterpret_cast<IsAttachedFn>(dlsym(library, "fakeFmodDspAttached"));
    auto process = reinterpret_cast<ProcessFn>(dlsym(library, "fakeFmodProcess"));
    auto lastChannels = reinterpret_cast<OutputChannelsFn>(
        dlsym(library, "fakeFmodLastOutputChannels"));
    if (!getSystem || !isAttached || !process || !lastChannels) { dlclose(library); return false; }

    for (int i = 0; i < 400 && !sprbedrock::audio::FmodMasterEfxBridge::attached(); ++i) {
        sprbedrock::audio::FmodMasterEfxBridge::tick(getSystem(), true, true, 0.35f);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    auto status = sprbedrock::audio::FmodMasterEfxBridge::status();
    if (!status.workerReady || !status.dspAttached || !isAttached()) {
        sprbedrock::audio::FmodMasterEfxBridge::stop();
        dlclose(library);
        std::fprintf(stderr, "bridge did not initialize/attach (worker=%d dsp=%d)\n",
                     status.workerReady, status.dspAttached);
        return false;
    }

    // Unsupported layouts and blocks too large for the bounded worker must remain
    // complete dry pass-throughs, including FMOD's output-channel report.
    {
        constexpr unsigned int largeFrames = 1500;
        std::vector<float> in(static_cast<std::size_t>(largeFrames) * 2);
        std::vector<float> out(in.size(), -99.0f);
        for (std::size_t i = 0; i < in.size(); ++i)
            in[i] = static_cast<float>(static_cast<int>(i % 37) - 18) / 20.0f;
        if (process(in.data(), out.data(), largeFrames, 2) != 0 || out != in ||
            lastChannels() != 2) {
            sprbedrock::audio::FmodMasterEfxBridge::stop(); dlclose(library);
            std::fprintf(stderr, "oversized stereo callback did not fully pass through\n");
            return false;
        }
    }
    {
        constexpr unsigned int monoLikeFrames = 64;
        std::vector<float> in(static_cast<std::size_t>(monoLikeFrames) * 3);
        std::vector<float> out(in.size(), -99.0f);
        for (std::size_t i = 0; i < in.size(); ++i)
            in[i] = static_cast<float>(i % 11) / 12.0f;
        if (process(in.data(), out.data(), monoLikeFrames, 3) != 0 || out != in ||
            lastChannels() != 3) {
            sprbedrock::audio::FmodMasterEfxBridge::stop(); dlclose(library);
            std::fprintf(stderr, "unsupported three-channel callback did not fully pass through\n");
            return false;
        }
    }

    // During the recent-UI window, the callback must preserve the exact current
    // FMOD block rather than substitute an asynchronous master-bus result.
    {
        constexpr unsigned int uiFrames = 64;
        std::array<float, uiFrames * 2> uiInput{};
        std::array<float, uiFrames * 2> uiOutput{};
        for (std::size_t i = 0; i < uiInput.size(); ++i)
            uiInput[i] = static_cast<float>(static_cast<int>(i % 13) - 6) / 9.0f;
        sprbedrock::audio::FmodMasterEfxBridge::setUiGateWindowMs(500);
        const auto before = sprbedrock::audio::FmodMasterEfxBridge::status().uiCallbackBypassBlocks;
        sprbedrock::audio::FmodSourceTap::noteUiSoundForTest();
        if (process(uiInput.data(), uiOutput.data(), uiFrames, 2) != 0 || uiOutput != uiInput) {
            sprbedrock::audio::FmodMasterEfxBridge::stop(); dlclose(library);
            std::fprintf(stderr, "recent UI callback was not passed through unchanged\n");
            return false;
        }
        const auto after = sprbedrock::audio::FmodMasterEfxBridge::status().uiCallbackBypassBlocks;
        if (after <= before) {
            sprbedrock::audio::FmodMasterEfxBridge::stop(); dlclose(library);
            std::fprintf(stderr, "UI direct-pass-through counter did not advance\n");
            return false;
        }
        sprbedrock::audio::FmodMasterEfxBridge::setUiGateWindowMs(0);
    }

    constexpr unsigned int frames = 256;
    std::array<float, frames * 2> input{};
    std::array<float, frames * 2> output{};
    input[0] = 0.8f;
    input[1] = 0.8f;
    double wetEnergy = 0.0;
    for (int block = 0; block < 36; ++block) {
        if (block != 0) input.fill(0.0f);
        output.fill(0.0f);
        if (process(input.data(), output.data(), frames, 2) != 0) {
            sprbedrock::audio::FmodMasterEfxBridge::stop();
            dlclose(library);
            return false;
        }
        if (block != 0) {
            for (float sample : output) wetEnergy += static_cast<double>(sample) * sample;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(6));
    }
    // With sends fail-closed to zero, loopback's direct component must not be added
    // on top of the original dry stream as a gain increase.
    input.fill(0.25f);
    double dryEnergy = 0.0;
    std::size_t drySamples = 0;
    for (int block = 0; block < 24; ++block) {
        output.fill(0.0f);
        process(input.data(), output.data(), frames, 2);
        std::this_thread::sleep_for(std::chrono::milliseconds(6));
        if (block >= 8) {
            for (float sample : output) { dryEnergy += sample * sample; ++drySamples; }
        }
    }
    const double dryRms = drySamples ? std::sqrt(dryEnergy / drySamples) : 0.0;
    status = sprbedrock::audio::FmodMasterEfxBridge::status();
    const bool active = isAttached();
    sprbedrock::audio::FmodMasterEfxBridge::stop();
    const bool detached = !isAttached();
    dlclose(library);
    if (!active || !detached || wetEnergy <= 1.0e-8 || !std::isfinite(wetEnergy) ||
        std::abs(dryRms - 0.25) > 0.02) {
        std::fprintf(stderr, "bridge verification failed (wetEnergy=%g, dryRms=%g, processed=%llu, drops=%llu)\n",
                     wetEnergy, dryRms, static_cast<unsigned long long>(status.processedBlocks),
                     static_cast<unsigned long long>(status.queueOverruns));
        return false;
    }
    return true;
}
}

int main() { return run() ? 0 : 1; }
