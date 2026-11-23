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
#include "audio/FmodChannelTap.hpp"
#include "audio/FmodSourceTap.hpp"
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
    using ProcessChannelFn = std::int32_t (*)(void*, const float*, float*, unsigned int, int);
    auto getSystem = reinterpret_cast<GetSystemFn>(dlsym(library, "fakeFmodSystem"));
    auto process = reinterpret_cast<ProcessFn>(dlsym(library, "fakeFmodProcess"));
    auto processMaster = reinterpret_cast<ProcessFn>(dlsym(library, "fakeFmodProcessMaster"));
    auto processChannel = reinterpret_cast<ProcessChannelFn>(
        dlsym(library, "fakeFmodProcessChannel"));
    if (!getSystem || !process || !processMaster || !processChannel) {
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

    if (mode == "hrtf_wet" || mode == "hrtf_nowet") {
        using Renderer = sprbedrock::audio::PushSourceRenderer;
        const bool wet = mode == "hrtf_wet";
        if (!Renderer::hrtfAvailable() || !Renderer::setHrtfEnabled(true)) return 1;
        void* channel = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x7070));
        const auto tapId = sprbedrock::audio::FmodChannelTap::attachFresh(getSystem(), channel);
        if (!tapId || !Renderer::publishChannelHrtfPosition(tapId, 0.0f, 0.0f, -2.0f)) return 1;
        sprbedrock::audio::FmodChannelTap::setHrtfRoutable(channel, true);
        if (wet) Renderer::publishChannelAcoustics(tapId, grantRoomPermission());
        std::array<float, kFrames * 2> source{}, channelOut{}, masterIn{}, output{};
        double tailEnergy = 0.0;
        for (int block = 0; block < 120; ++block) {
            source.fill(0.0f);
            if (block == 0) for (int i = 0; i < 64; ++i) source[i] = 0.45f;
            processChannel(channel, source.data(), channelOut.data(), kFrames, 2);
            processMaster(masterIn.data(), output.data(), kFrames, 2);
            if (block >= 35) for (float v : output) tailEnergy += static_cast<double>(v) * v;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        auto stats = Renderer::status();
        std::printf("[hrtf-wet] enabled=%d late-energy=%g rendered=%llu\n", wet, tailEnergy,
                    static_cast<unsigned long long>(stats.blocksRendered));
        Renderer::setHrtfEnabled(false);
        sprbedrock::audio::FmodChannelTap::detachChannel(channel);
        return wet ? (tailEnergy > 1.0e-6 && stats.blocksRendered > 0 ? 0 : 1)
                   : (tailEnergy < 1.0e-6 ? 0 : 1);
    }

    if (mode == "hrtf" || mode == "hrtf_level") {
        using Renderer = sprbedrock::audio::PushSourceRenderer;
        if (!Renderer::hrtfAvailable() || !Renderer::setHrtfEnabled(true)) {
            std::fprintf(stderr, "[per-source] OpenAL Soft HRTF loopback unavailable\n");
            return 1;
        }
        constexpr std::uintptr_t kHrtfChannelAddress = 0x7001;
        void* const channel = reinterpret_cast<void*>(kHrtfChannelAddress);
        const std::uint32_t tapId =
            sprbedrock::audio::FmodChannelTap::attachFresh(getSystem(), channel);
        using SetDistanceRangeFn = void (*)(void*, float, float);
        auto setDistanceRange = reinterpret_cast<SetDistanceRangeFn>(
            dlsym(library, "fakeFmodSetChannel3DMinMaxDistance"));
        if (mode == "hrtf_level" && setDistanceRange != nullptr)
            setDistanceRange(channel, 2.0f, 32.0f);
        float minDistance = 1.0f, maxDistance = 1.0e7f;
        const bool distanceRangeRead =
            sprbedrock::audio::FmodSourceTap::channel3DMinMaxDistance(
                channel, minDistance, maxDistance);
        if (tapId == 0 || !distanceRangeRead ||
            (mode == "hrtf_level" &&
             (std::abs(minDistance - 2.0f) > 1.0e-4f ||
              std::abs(maxDistance - 32.0f) > 1.0e-4f)) ||
            !Renderer::publishChannelHrtfPosition(tapId, -2.0f, 0.0f, -3.0f,
                                                   minDistance, maxDistance)) {
            std::fprintf(stderr, "[per-source] HRTF channel/pose setup failed\n");
            return 1;
        }
        sprbedrock::audio::FmodChannelTap::setHrtfRoutable(channel, true);
        std::array<float, kFrames * 2> source{};
        for (int f = 0; f < 96; ++f) {
            source[static_cast<std::size_t>(f) * 2] = 0.45f;
            source[static_cast<std::size_t>(f) * 2 + 1] = 0.45f;
        }
        if (mode == "hrtf_level") {
            // Equal-energy tones make the input RMS and HRTF makeup gain measurable;
            // same-angle positions at 2 and 4 units check the FMOD min-distance scale
            // and inverse-distance attenuation without introducing occlusion.
            for (int n = 0; n < kFrames; ++n) {
                const float tone = 0.2f * std::sin(
                    2.0 * 3.14159265358979323846 * 5 * n / kFrames) +
                    0.2f * std::sin(
                    2.0 * 3.14159265358979323846 * 50 * n / kFrames);
                source[static_cast<std::size_t>(2 * n)] = tone;
                source[static_cast<std::size_t>(2 * n + 1)] = tone;
            }
            auto measureAt = [&](float distance) {
                Renderer::publishChannelHrtfPosition(tapId, 0.0f, 0.0f, -distance,
                                                      minDistance, maxDistance);
                double energy = 0.0;
                for (int block = 0; block < 80; ++block) {
                    std::array<float, kFrames * 2> channelOut{};
                    std::array<float, kFrames * 2> dryIn{};
                    std::array<float, kFrames * 2> dryOut{};
                    processChannel(channel, source.data(), channelOut.data(), kFrames, 2);
                    processMaster(dryIn.data(), dryOut.data(), kFrames, 2);
                    if (block >= 16) {
                        for (float sample : dryOut)
                            energy += static_cast<double>(sample) * sample;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                return energy;
            };
            const double nearEnergy = measureAt(2.0f);
            const double farEnergy = measureAt(4.0f);
            const double inputEnergy = 0.2 * 0.2 * 2.0 * kFrames * 64.0;
            const double nearRatio = nearEnergy / inputEnergy;
            const double distanceRatio = nearEnergy / farEnergy;
            std::printf("[per-source] HRTF level: near/input=%g near/far=%g\n",
                        nearRatio, distanceRatio);
            Renderer::setHrtfEnabled(false);
            sprbedrock::audio::FmodChannelTap::detachChannel(channel);
            return nearRatio > 0.6 && nearRatio < 1.5 &&
                           distanceRatio > 3.2 && distanceRatio < 4.8
                       ? 0
                       : 1;
        }
        double returnedEnergy = 0.0;
        double leftEnergy = 0.0;
        double rightEnergy = 0.0;
        bool originalWasMuted = true;
        for (int block = 0; block < 24; ++block) {
            std::array<float, kFrames * 2> channelOut{};
            std::array<float, kFrames * 2> dryIn{};
            std::array<float, kFrames * 2> dryOut{};
            processChannel(channel, source.data(), channelOut.data(), kFrames, 2);
            for (float sample : channelOut) originalWasMuted &= sample == 0.0f;
            processMaster(dryIn.data(), dryOut.data(), kFrames, 2);
            for (std::size_t frame = 0; frame < kFrames; ++frame) {
                const double left = dryOut[frame * 2];
                const double right = dryOut[frame * 2 + 1];
                leftEnergy += left * left;
                rightEnergy += right * right;
                returnedEnergy += left * left + right * right;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const bool disabled = Renderer::setHrtfEnabled(false);
        std::array<float, kFrames * 2> passThrough{};
        processChannel(channel, source.data(), passThrough.data(), kFrames, 2);
        bool dryRestored = true;
        for (std::size_t i = 0; i < source.size(); ++i)
            dryRestored &= passThrough[i] == source[i];
        std::array<float, kFrames * 2> dryIn{};
        std::array<float, kFrames * 2> dryOut{};
        for (int i = 0; i < 4; ++i) {
            processMaster(dryIn.data(), dryOut.data(), kFrames, 2);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        sprbedrock::audio::FmodChannelTap::detachChannel(channel);

        // Reusing the renderer after disable/retire must not keep a stale channel-ID
        // map entry or leak the previous source's left-side pose into the new one.
        constexpr std::uintptr_t kSecondHrtfChannelAddress = 0x7002;
        void* const secondChannel = reinterpret_cast<void*>(kSecondHrtfChannelAddress);
        const std::uint32_t secondTapId =
            sprbedrock::audio::FmodChannelTap::attachFresh(getSystem(), secondChannel);
        bool rightWasMuted = true;
        double secondLeftEnergy = 0.0;
        double secondRightEnergy = 0.0;
        double secondEnergy = 0.0;
        bool secondSetup = secondTapId != 0 && Renderer::setHrtfEnabled(true) &&
            Renderer::publishChannelHrtfPosition(secondTapId, 2.0f, 0.0f, -3.0f);
        sprbedrock::audio::FmodChannelTap::setHrtfRoutable(secondChannel, secondSetup);
        if (secondSetup) {
            for (int block = 0; block < 20; ++block) {
                std::array<float, kFrames * 2> channelOut{};
                processChannel(secondChannel, source.data(), channelOut.data(), kFrames, 2);
                for (float sample : channelOut) rightWasMuted &= sample == 0.0f;
                processMaster(dryIn.data(), dryOut.data(), kFrames, 2);
                for (std::size_t frame = 0; frame < kFrames; ++frame) {
                    const double left = dryOut[frame * 2];
                    const double right = dryOut[frame * 2 + 1];
                    secondLeftEnergy += left * left;
                    secondRightEnergy += right * right;
                    secondEnergy += left * left + right * right;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        Renderer::setHrtfEnabled(false);
        sprbedrock::audio::FmodChannelTap::detachChannel(secondChannel);
        std::printf("[per-source] HRTF: available=%d enabled=%d muted=%d "
                    "energy=%g left=%g right=%g dryRestored=%d "
                    "reusedEnergy=%g reusedLeft=%g reusedRight=%g\n",
                    Renderer::hrtfAvailable() ? 1 : 0, Renderer::hrtfEnabled() ? 1 : 0,
                    originalWasMuted ? 1 : 0, returnedEnergy, leftEnergy, rightEnergy,
                    dryRestored ? 1 : 0, secondEnergy, secondLeftEnergy, secondRightEnergy);
        return disabled && dryRestored && originalWasMuted && returnedEnergy > 1.0e-6 &&
                       leftEnergy > rightEnergy * 1.05 && secondSetup && rightWasMuted &&
                       secondEnergy > 1.0e-6 && secondRightEnergy > secondLeftEnergy * 1.05
                   ? 0
                   : 1;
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
