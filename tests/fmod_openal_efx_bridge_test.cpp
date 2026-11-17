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

    // Attach ready and default-silent (zero commanded wet, zero acoustics).
    for (int i = 0; i < 400 && !sprbedrock::audio::FmodMasterEfxBridge::attached(); ++i) {
        sprbedrock::audio::FmodMasterEfxBridge::tick(getSystem(), true, true, 0.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    auto status = sprbedrock::audio::FmodMasterEfxBridge::status();
    if (!status.workerReady || !status.dspAttached || !isAttached() ||
        status.inputPermitted || status.outputPermission != 0.0f) {
        sprbedrock::audio::FmodMasterEfxBridge::stop();
        dlclose(library);
        std::fprintf(stderr, "bridge attach/default-silent state invalid (worker=%d dsp=%d inPerm=%d outPerm=%g)\n",
                     status.workerReady, status.dspAttached, status.inputPermitted,
                     status.outputPermission);
        return false;
    }

    // Unsupported layouts and blocks exceeding worker max capacity remain exact pass-through.
    {
        constexpr unsigned int largeFrames = 2500;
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

    // Recent UI window passes dry audio through bit-exact.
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

    // Phase 1: default-silent startup (no world acoustics) must produce ZERO wet tail
    // and ZERO delayed dry impulse duplication on block 1+, with bit-exact dry RMS.
    constexpr unsigned int frames = 256;
    std::array<float, frames * 2> input{};
    std::array<float, frames * 2> output{};
    input[0] = 0.8f;
    input[1] = 0.8f;
    double unauthorizedTailEnergy = 0.0;
    for (int block = 0; block < 20; ++block) {
        if (block != 0) input.fill(0.0f);
        output.fill(-1.0f);
        if (process(input.data(), output.data(), frames, 2) != 0 || output != input) {
            sprbedrock::audio::FmodMasterEfxBridge::stop();
            dlclose(library);
            std::fprintf(stderr, "default-silent block %d altered dry signal\n", block);
            return false;
        }
        if (block != 0) {
            for (float s : output) unauthorizedTailEnergy += static_cast<double>(s) * s;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    input.fill(0.25f);
    double dryEnergy = 0.0;
    std::size_t drySamples = 0;
    for (int block = 0; block < 16; ++block) {
        output.fill(0.0f);
        process(input.data(), output.data(), frames, 2);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        for (float s : output) { dryEnergy += static_cast<double>(s) * s; ++drySamples; }
    }
    const double dryRms = drySamples ? std::sqrt(dryEnergy / drySamples) : 0.0;

    // Phase 2: valid fresh world acoustics grant permission and render genuine OpenAL
    // EFX reverb tail while keeping block-0 dry impulse exact.
    sprbedrock::spr::AcousticResult cave{};
    cave.evaluated = true;
    cave.sendGain = {0.45f, 0.65f, 0.75f, 0.55f};
    cave.sendCutoff = {0.9f, 0.88f, 0.84f, 0.80f};
    sprbedrock::audio::FmodMasterEfxBridge::publishRoomShape(2.2f, 0.45f, 0.88f);
    sprbedrock::audio::FmodMasterEfxBridge::publishAcoustics(cave);
    sprbedrock::audio::FmodMasterEfxBridge::tick(getSystem(), true, true, 0.60f);

    double permittedWetEnergy = 0.0;
    bool dryImpulseExact = false;
    for (int block = 0; block < 36; ++block) {
        input.fill(0.0f);
        if (block == 4) {
            for (int i = 0; i < 32; ++i) {
                input[static_cast<std::size_t>(i * 2)] = 0.75f;
                input[static_cast<std::size_t>(i * 2 + 1)] = 0.75f;
            }
        }
        output.fill(0.0f);
        if (process(input.data(), output.data(), frames, 2) != 0) {
            sprbedrock::audio::FmodMasterEfxBridge::stop();
            dlclose(library);
            return false;
        }
        if (block == 4) {
            dryImpulseExact = std::abs(output[0] - 0.75f) < 1.0e-5f &&
                              std::abs(output[1] - 0.75f) < 1.0e-5f;
        } else if (block >= 6) {
            for (float s : output) permittedWetEnergy += static_cast<double>(s) * s;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(6));
    }

    status = sprbedrock::audio::FmodMasterEfxBridge::status();
    const bool active = isAttached();
    sprbedrock::audio::FmodMasterEfxBridge::stop();
    const bool detached = !isAttached();
    dlclose(library);

    if (!active || !detached || unauthorizedTailEnergy != 0.0 ||
        std::abs(dryRms - 0.25) > 1.0e-5 || !dryImpulseExact ||
        !(permittedWetEnergy > 1.0e-5) || !std::isfinite(permittedWetEnergy) ||
        !status.inputPermitted || !(status.appliedRoomDecay > 2.0f)) {
        std::fprintf(stderr,
                     "bridge verification failed (unauthWet=%g, dryRms=%g, dryExact=%d, "
                     "permWet=%g, inPerm=%d, decay=%g, processed=%llu, drops=%llu)\n",
                     unauthorizedTailEnergy, dryRms, dryImpulseExact ? 1 : 0,
                     permittedWetEnergy, status.inputPermitted ? 1 : 0,
                     status.appliedRoomDecay,
                     static_cast<unsigned long long>(status.processedBlocks),
                     static_cast<unsigned long long>(status.queueOverruns));
        return false;
    }
    return true;
}
}

int main() { return run() ? 0 : 1; }
