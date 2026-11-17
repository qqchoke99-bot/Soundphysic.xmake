// Verifies per-source OpenAL EFX rendering:
//   silent - idle renderer adds zero wet energy and zero live sources
//   wet    - unpermitted channel audio is suppressed (zero leak), permitted channel
//            audio renders genuine wet reverb return with untouched dry input, and
//            retire() reclaims the OpenAL source slot cleanly
//   cap    - exceeding kMaxSources caps live sources without stalling or corrupting

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <dlfcn.h>
#include <string>
#include <thread>
#include <vector>

#include "audio/FmodMasterEfxBridge.hpp"
#include "audio/PushSourceRenderer.hpp"

namespace {
constexpr int kFrames = 256;
}

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "wet";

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

    for (int i = 0; i < 400 && !sprbedrock::audio::FmodMasterEfxBridge::attached(); ++i) {
        sprbedrock::audio::FmodMasterEfxBridge::tick(getSystem(), true, true, 0.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    struct Guard {
        void* lib;
        ~Guard() {
            sprbedrock::audio::FmodMasterEfxBridge::stop();
            dlclose(lib);
        }
    } guard{library};

    if (!sprbedrock::audio::PushSourceRenderer::running() ||
        !sprbedrock::audio::PushSourceRenderer::status().enabled) {
        std::fprintf(stderr, "[per-source] renderer did not start with bridge\n");
        return 1;
    }

    auto driveSilentDry = [&](int blocks) -> double {
        double wetEnergy = 0.0;
        std::array<float, kFrames * 2> dryIn{};
        for (int i = 0; i < blocks; ++i) {
            std::array<float, kFrames * 2> dryOut{};
            process(dryIn.data(), dryOut.data(), kFrames, 2);
            for (float s : dryOut) wetEnergy += static_cast<double>(s) * s;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return wetEnergy;
    };

    auto grantRoomPermission = [&]() {
        sprbedrock::spr::AcousticResult room{};
        room.evaluated = true;
        room.sendGain = {0.55f, 0.65f, 0.70f, 0.45f};
        room.sendCutoff = {0.9f, 0.85f, 0.8f, 0.75f};
        room.echoSendGain = 0.25f;
        room.echoDelay = 0.11f;
        room.echoLrDelay = 0.08f;
        room.echoDamping = 0.55f;
        room.echoFeedback = 0.40f;
        room.echoSpread = -0.4f;
        sprbedrock::audio::FmodMasterEfxBridge::publishRoomShape(2.0f, 0.4f, 0.88f);
        sprbedrock::audio::FmodMasterEfxBridge::publishAcoustics(room);
        sprbedrock::audio::FmodMasterEfxBridge::tick(getSystem(), true, true, 0.60f);
        return room;
    };

    if (mode == "silent") {
        const double leak = driveSilentDry(12);
        const auto after = sprbedrock::audio::PushSourceRenderer::status();
        std::printf("[per-source] silent: submitted=%llu live=%u leak=%g\n",
                    static_cast<unsigned long long>(after.blocksSubmitted),
                    after.liveSources, leak);
        return (after.blocksSubmitted == 0 && after.liveSources == 0 && leak == 0.0) ? 0 : 1;
    }

    if (mode == "cap") {
        const auto room = grantRoomPermission();
        std::array<float, kFrames * 2> block{};
        for (std::size_t ch = 0; ch < sprbedrock::audio::PushSourceRenderer::kMaxSources + 8;
             ++ch) {
            const auto id = static_cast<std::uint32_t>(ch + 1);
            sprbedrock::audio::PushSourceRenderer::publishChannelAcoustics(id, room);
            block[0] = 0.1f;
            for (int attempt = 0; attempt < 8; ++attempt) {
                if (sprbedrock::audio::PushSourceRenderer::submit(
                        id, block.data(), kFrames, 2, 1.0f))
                    break;
                driveSilentDry(1);
            }
        }
        driveSilentDry(20);
        const auto after = sprbedrock::audio::PushSourceRenderer::status();
        std::printf("[per-source] cap: live=%u rendered=%llu dropped=%llu capHits=%u\n",
                    after.liveSources,
                    static_cast<unsigned long long>(after.blocksRendered),
                    static_cast<unsigned long long>(after.blocksDropped),
                    after.sourceCapHits);
        if (after.liveSources > sprbedrock::audio::PushSourceRenderer::kMaxSources ||
            after.sourceCapHits == 0) {
            std::fprintf(stderr, "[per-source] cap handling invalid (live=%u capHits=%u)\n",
                         after.liveSources, after.sourceCapHits);
            return 1;
        }
        return 0;
    }

    // 1. Without world permission, submitted per-source audio must be drained with zero
    // wet leak and zero rendered blocks.
    std::array<float, kFrames * 2> impulse{};
    for (int i = 0; i < 48; ++i) {
        impulse[static_cast<std::size_t>(i * 2)] = 0.7f;
        impulse[static_cast<std::size_t>(i * 2 + 1)] = 0.7f;
    }
    for (int i = 0; i < 8; ++i) {
        sprbedrock::audio::PushSourceRenderer::submit(1u, impulse.data(), kFrames, 2, 1.0f);
        if (driveSilentDry(1) != 0.0) {
            std::fprintf(stderr, "[per-source] unpermitted channel leaked wet audio\n");
            return 1;
        }
    }
    const auto gated = sprbedrock::audio::PushSourceRenderer::status();
    if (gated.blocksRendered != 0 || gated.blocksSuppressed == 0) {
        std::fprintf(stderr, "[per-source] gate did not suppress blocks (rendered=%llu supp=%llu)\n",
                     static_cast<unsigned long long>(gated.blocksRendered),
                     static_cast<unsigned long long>(gated.blocksSuppressed));
        return 1;
    }

    // 2. With world + channel acoustics, feeding ONLY the per-source path (master dry = 0)
    // must produce genuine OpenAL EFX wet reverb on the master bridge output.
    const auto room = grantRoomPermission();
    sprbedrock::audio::PushSourceRenderer::publishChannelAcoustics(1u, room);
    double perSourceWet = 0.0;
    std::array<float, kFrames * 2> silence{};
    for (int i = 0; i < 32; ++i) {
        const auto& src = (i < 2) ? impulse : silence;
        sprbedrock::audio::PushSourceRenderer::submit(1u, src.data(), kFrames, 2, 1.0f);
        perSourceWet += driveSilentDry(1);
    }

    const auto active = sprbedrock::audio::PushSourceRenderer::status();
    if (active.blocksRendered == 0 || active.liveSources == 0 || !(perSourceWet > 1.0e-5)) {
        std::fprintf(stderr,
                     "[per-source] permitted channel failed (rendered=%llu live=%u wet=%g)\n",
                     static_cast<unsigned long long>(active.blocksRendered),
                     active.liveSources, perSourceWet);
        return 1;
    }

    // 3. Retiring the channel releases the OpenAL slot cleanly.
    sprbedrock::audio::PushSourceRenderer::retire(1u);
    driveSilentDry(4);
    const auto retired = sprbedrock::audio::PushSourceRenderer::status();
    std::printf("[per-source] wet: rendered=%llu suppressed=%llu wet=%g liveAfterRetire=%u\n",
                static_cast<unsigned long long>(active.blocksRendered),
                static_cast<unsigned long long>(gated.blocksSuppressed),
                perSourceWet, retired.liveSources);
    return (retired.liveSources == 0 && retired.sourcesRetired >= 1) ? 0 : 1;
}
