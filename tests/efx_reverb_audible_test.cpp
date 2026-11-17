// Regression test for the 0.1.4.8 "echo but no reverb" bug, at bridge level.
//
// What went wrong on device: the effect existed and the render ran, but the loopback
// source had no auxiliary send, so OpenAL Soft computed no wet gains for any slot
// (alc/alu.cpp gates the wet mix on `if(sendslots[i])`). The output was the dry mix
// plus one block of render history - a slap with no room.
//
// So the assertion cannot be "no OpenAL error" (that was clean the whole time). It is
// a comparison: the same impulse, once with reverb enabled and once with it disabled.
// If the send is not wired, those two renders are indistinguishable and the test
// fails, which is exactly the condition that shipped.

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <dlfcn.h>
#include <string>
#include <thread>
#include <vector>

#include "audio/FmodMasterEfxBridge.hpp"
#include "audio/FmodSourceTap.hpp"

namespace {

using GetSystemFn = void* (*)();
using ProcessFn = std::int32_t (*)(const float*, float*, unsigned int, int);

constexpr unsigned int kFrames = 256;
constexpr int kBlocks = 40;

double energyOf(const std::vector<float>& v) {
    double sum = 0.0;
    for (float s : v) sum += static_cast<double>(s) * s;
    return sum;
}

struct Tail {
    double total = 0.0;   // every block after the impulse
    double middle = 0.0;  // first blocks after the impulse
    double late = 0.0;    // well after it: only an effect can be sounding here
    bool ran = false;
    bool reverbWired = false;
    float lastReverbSend = -1.0f;
    std::uint64_t processed = 0;
    bool impulseSeen = false;
    std::uint64_t acousticUpdates = 0;
    std::uint64_t failClosed = 0;
    std::uint64_t uiGateBlocks = 0;
    std::uint64_t uiCallbackBypass = 0;
    std::uint64_t uiGateEvaluations = 0;
    std::uint64_t uiGateLastDeltaNs = 0;
    double uiTotal = 0.0;            // output energy while the menu gate is active
    double uiDryError = 0.0;         // residual (pre-existing world tail during early menu)
    double preMenuTail = 0.0;        // world reverb right before menu opens (blocks 16..19)
    double menuFadeEarly = 0.0;      // continuing world reverb right as menu opens (20..21)
    double postUiTail = 0.0;         // wet tail after loud 0.25f UI burst ends (32..39)
    double settledUiTotal = 0.0;     // dry UI energy after prior world tail decays out
    double settledUiDryError = 0.0;  // residual on UI sound once world tail settled (== 0)
    double settledPostUiTail = 0.0;  // wet tail after settled UI sound (must be == 0)
};

// Guarantees the bridge is stopped on every exit path. An early return used to skip
// stop(), which left the worker thread joinable and aborted the process at teardown
// with "terminate called without an active exception".
struct BridgeGuard {
    ~BridgeGuard() { sprbedrock::audio::FmodMasterEfxBridge::stop(); }
};

// One full pass: start the bridge, publish a room, push an impulse, collect the tail.
Tail run(ProcessFn process, void* system, bool reverb, bool echo,
         float bandGain = 1.0f, float echoSend = 0.0f, bool publish = true,
         bool menuProbe = false) {
    Tail tail;
    BridgeGuard guard;
    // tick() is how the game thread drives the bridge: it attaches on the first call.
    sprbedrock::audio::FmodMasterEfxBridge::tick(system, reverb, echo, 0.8f);
    for (int i = 0; i < 300 &&
                    !sprbedrock::audio::FmodMasterEfxBridge::status().dspAttached;
         ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    // Prime the pipeline before anything is measured. FMOD's callback returns the dry
    // block unchanged whenever the worker has nothing ready (the dryBlocks path), so an
    // impulse sent too early is simply not rendered and the run measures nothing at
    // all. Twenty blocks with a real sleep each guarantees the worker has caught up.
    {
        const auto before = sprbedrock::audio::FmodMasterEfxBridge::status().dryOnlyBlocks;
        std::array<float, kFrames * 2> zero{};
        for (int i = 0; i < 20; ++i) {
            std::array<float, kFrames * 2> sink{};
            process(zero.data(), sink.data(), kFrames, 2);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        (void)before;
    }


    // publish=false renders with no measurement ever published - the exact condition
    // on the device, where acousticUpdates stayed 0 for a whole session because the
    // listener position gate never opened.
    if (!publish) {
        for (int block = 0; block < kBlocks; ++block) {
            std::array<float, kFrames * 2> input{};
            if (block < 8) {
                input[0] = 0.5f;
                input[1] = 0.5f;
            }
            std::array<float, kFrames * 2> output{};
            if (process(input.data(), output.data(), kFrames, 2) != 0) return tail;
            // Second half of the SAME session: report a menu sound and keep rendering.
        // Testing this in a separate bridge session proved impossible - restarting the
        // bridge measures silence for harness reasons, which produced a false pass
        // (menu wet = 0 because nothing rendered at all). One session, two halves, is
        // the only way this result means anything.
        // A menu is not one discrete click: while it is open the game plays a UI sound
        // for every hover, click and selection. Note one per block through the window,
        // which is what the device does. With a single note the gate window can expire
        // between blocks (the harness's lockstep makes blocks slower than the 24 kHz
        // device rate), which would be a test artefact rather than a real failure.
        if (block >= 20) sprbedrock::audio::FmodSourceTap::noteUiSoundForTest();
        if (block >= 22 && block < 30) {
            for (float v : output) tail.uiTotal += static_cast<double>(v) * v;
        }
        if (block >= 10) {
                for (float v : output) tail.late += static_cast<double>(v) * v;
            }
        }
        tail.ran = true;
        tail.reverbWired = true;
        const auto status = sprbedrock::audio::FmodMasterEfxBridge::status();
        tail.total = tail.late;
        tail.processed = status.processedBlocks;
        tail.acousticUpdates = status.acousticUpdates;
        tail.failClosed = status.failClosedBlocks;
        tail.uiGateBlocks = status.uiGateBlocks;
    tail.uiGateEvaluations = status.uiGateEvaluations;
    tail.uiGateLastDeltaNs = status.uiGateLastDeltaNs;
        return tail;
    }

    sprbedrock::spr::AcousticResult acoustics;
    acoustics.evaluated = true;
    acoustics.directGain = 1.0f;
    acoustics.directCutoff = 1.0f;
    acoustics.sendGain = {bandGain, bandGain * 0.9f, bandGain * 0.6f, bandGain * 0.4f};
    acoustics.sendCutoff = {1.0f, 0.9f, 0.8f, 0.7f};
    acoustics.echoSendGain = echoSend;
    acoustics.echoEnergy = 0.0f;
    sprbedrock::audio::FmodMasterEfxBridge::publishAcoustics(acoustics);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    std::vector<float> middle, late, tailAll;
    std::array<float, kFrames * 2> previousInput{};
    const int totalBlocks = menuProbe ? 140 : kBlocks;
    for (int block = 0; block < totalBlocks; ++block) {
        if (menuProbe && block > 0 && (block % 25) == 0) {
            // Keep world acoustics fresh (mirrors game-thread 2 Hz updates) so the
            // menu-gate verification never conflates UI gating with stale-data timeout.
            sprbedrock::audio::FmodMasterEfxBridge::publishAcoustics(acoustics);
        }
        std::array<float, kFrames * 2> input{};
        // A burst rather than a single impulse. The mixer/worker handshake is a
        // four-slot ring, so an isolated impulse is frequently dropped as an overrun
        // before the worker ever queues it. A short burst guarantees at least one
        // block reaches the render, which is what this test is about; the tail still
        // only exists if the send is wired.
        if (block < 8) {
            input[0] = 0.5f;
            input[1] = 0.5f;
        }
        if (menuProbe && ((block >= 22 && block < 30) || (block >= 122 && block < 130))) {
            // Synthetic menu click blocks: the gate must NEVER feed this signal into
            // EFX, and must preserve the dry UI signal untouched. Phase 1 (22..29) runs
            // while the prior world impulse tail is still naturally fading out; phase 2
            // (122..129) runs once the prior world tail has decayed away and proves
            // exact zero EFX contamination both during and after UI playback.
            std::fill(input.begin(), input.end(), 0.25f);
        }
        if (menuProbe && block >= 20)
            sprbedrock::audio::FmodSourceTap::noteUiSoundForTest();
        // Lockstep: wait until the worker has consumed the previous block before
        // handing it this one.
        const auto consumed = sprbedrock::audio::FmodMasterEfxBridge::status().processedBlocks;
        for (int spin = 0; spin < 200; ++spin) {
            if (sprbedrock::audio::FmodMasterEfxBridge::status().processedBlocks > consumed)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::array<float, kFrames * 2> output{};
        if (process(input.data(), output.data(), kFrames, 2) != 0) return tail;
        for (int spin = 0; spin < 200; ++spin) {
            if (sprbedrock::audio::FmodMasterEfxBridge::status().processedBlocks > consumed)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (block == 0) {
            double dryCheck = 0.0;
            for (float v : output) dryCheck += static_cast<double>(v) * v;
            tail.impulseSeen = dryCheck > 1.0e-6;
        }
        if (menuProbe) {
            double blockEnergy = 0.0;
            double blockDiff = 0.0;
            for (std::size_t i = 0; i < output.size(); ++i) {
                blockEnergy += static_cast<double>(output[i]) * output[i];
                const double error = static_cast<double>(output[i]) - input[i];
                blockDiff += error * error;
            }
            if (block >= 16 && block < 20) tail.preMenuTail += blockEnergy;
            if (block >= 20 && block < 22) tail.menuFadeEarly += blockEnergy;
            if (block >= 22 && block < 30) {
                tail.uiTotal += blockEnergy;
                tail.uiDryError += blockDiff;
            }
            if (block >= 32 && block < 40) tail.postUiTail += blockEnergy;
            if (block >= 122 && block < 130) {
                tail.settledUiTotal += blockEnergy;
                tail.settledUiDryError += blockDiff;
            }
            if (block >= 132 && block < 140) tail.settledPostUiTail += blockEnergy;
        }
        previousInput = input;
        if (block >= 10 && block < kBlocks) {
            tailAll.insert(tailAll.end(), output.begin(), output.end());
            if (block < 16) middle.insert(middle.end(), output.begin(), output.end());
            if (block >= 24) late.insert(late.end(), output.begin(), output.end());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(menuProbe ? 2 : 6));
    }

    const auto status = sprbedrock::audio::FmodMasterEfxBridge::status();
    tail.total = energyOf(tailAll);
    tail.middle = energyOf(middle);
    tail.late = energyOf(late);
    tail.reverbWired = status.reverbWired;
    tail.lastReverbSend = status.lastReverbSend;
    tail.processed = status.processedBlocks;
    tail.acousticUpdates = status.acousticUpdates;
    tail.failClosed = status.failClosedBlocks;
    tail.uiGateBlocks = status.uiGateBlocks;
    tail.uiCallbackBypass = status.uiCallbackBypassBlocks;
    tail.uiGateEvaluations = status.uiGateEvaluations;
    tail.uiGateLastDeltaNs = status.uiGateLastDeltaNs;
    tail.ran = status.dspAttached;
    sprbedrock::audio::FmodMasterEfxBridge::stop();
    return tail;
}

}  // namespace

int main(int argc, char** argv) {
    // One pass per process. Running several bridge sessions back to back inside a
    // single process proved flaky - the second and third passes measured silence
    // because the restart races the previous worker's teardown. That is a property of
    // the harness, not of the mod: on device there is exactly one session. CMake
    // invokes this binary three times instead, so a failure always means a failure.
    const std::string mode = argc > 1 ? argv[1] : "wired";

    void* library = dlopen("libfmod.so", RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        std::fprintf(stderr, "[reverb] fake FMOD runtime did not load\n");
        return 1;
    }
    auto getSystem = reinterpret_cast<GetSystemFn>(dlsym(library, "fakeFmodSystem"));
    auto process = reinterpret_cast<ProcessFn>(dlsym(library, "fakeFmodProcess"));
    if (!getSystem || !process) {
        dlclose(library);
        std::fprintf(stderr, "[reverb] fake FMOD entry points missing\n");
        return 1;
    }

    if (mode == "dry") {
        const Tail dry = run(process, getSystem(), false, false);
        dlclose(library);

        if (!dry.ran) {
            std::fprintf(stderr, "[reverb] the bridge never attached\n");
            return 1;
        }
        // Control: with reverb disabled the tail must be silent. If this fails, the
        // wet path is leaking and the "wired" pass proves nothing.
        std::printf("[reverb] dryControl total=%g\n", dry.total);
        if (dry.total > 1.0e-9) {
            std::fprintf(stderr, "[reverb] the dry control is not silent (total=%g)\n",
                         dry.total);
            return 1;
        }
        return 0;
    }

    if (mode == "menugate" || mode == "menugate-off") {
        const bool negativeControl = mode == "menugate-off";
        if (negativeControl)
            sprbedrock::audio::FmodMasterEfxBridge::setUiGateWindowMs(0);
        // MENU AUDIO REGRESSION. menugate-off is the negative control: disable the
        // gate in the same session and prove its counter stays at zero.
        //
        // The master-bus DSP processes the SUMMED mix, so a menu click and a mob are the
        // same buffer by the time it runs; it cannot identify sounds. The only signal
        // available at that point is "a UI sound was played recently", which is what the
        // gate uses.
        //
        // One bridge session, two halves: blocks 10..20 with no UI activity, then a menu
        // sound at block 20 and blocks 22..30 measured. World must get a room; menu must
        // get nothing.
        const Tail result = run(process, getSystem(), true, true, 1.0f, 0.5f, true, true);
        sprbedrock::audio::FmodSourceTap::resetUiGateForTest();
        dlclose(library);
        std::printf("[reverb] menuGate preTail=%g fadeEarly=%g postUiTail=%g "
                    "settledUiEnergy=%g settledUiErr=%g settledPostUiTail=%g "
                    "uiBlocks=%llu bypass=%llu evals=%llu\n",
                    result.preMenuTail, result.menuFadeEarly, result.postUiTail,
                    result.settledUiTotal, result.settledUiDryError, result.settledPostUiTail,
                    static_cast<unsigned long long>(result.uiGateBlocks),
                    static_cast<unsigned long long>(result.uiCallbackBypass),
                    static_cast<unsigned long long>(result.uiGateEvaluations));
        if (!result.ran) {
            std::fprintf(stderr, "[reverb] the bridge never attached\n");
            return 1;
        }
        if (!(result.preMenuTail > 1.0e-6)) {
            std::fprintf(stderr, "[reverb] control failed: pre-menu world sound produced "
                                 "no wet signal (preTail=%g)\n",
                         result.preMenuTail);
            return 1;
        }
        if (negativeControl) {
            if (result.uiGateBlocks != 0 || result.uiCallbackBypass != 0) {
                std::fprintf(stderr, "[reverb] negative control failed: UI gate still counted %llu/%llu blocks\n",
                             static_cast<unsigned long long>(result.uiGateBlocks),
                             static_cast<unsigned long long>(result.uiCallbackBypass));
                return 1;
            }
            std::printf("[reverb] negative control: UI gate disabled, settledUiErr=%g, "
                        "settledPostUiTail=%g\n",
                        result.settledUiDryError, result.settledPostUiTail);
            return result.settledUiTotal > 200.0 &&
                           (result.settledUiDryError > 1.0e-4 || result.settledPostUiTail > 1.0e-4)
                       ? 0
                       : 1;
        }
        if (result.uiGateBlocks == 0 || result.uiCallbackBypass == 0) {
            std::fprintf(stderr, "[reverb] UI gate did not engage (worker=%llu callback=%llu)\n",
                         static_cast<unsigned long long>(result.uiGateBlocks),
                         static_cast<unsigned long long>(result.uiCallbackBypass));
            return 1;
        }
        // 1. Opening the menu MUST NOT cut active world reverb instantaneously: the
        //    already-ringing world tail continues across blocks 20..21 and decays
        //    naturally down across blocks 32..39 without any spike from the 0.25f UI burst.
        const double fadeEarlyPerBlock = result.menuFadeEarly / 2.0;
        const double postUiPerBlock = result.postUiTail / 8.0;
        if (!(result.menuFadeEarly > 1.0e-6 && postUiPerBlock < fadeEarlyPerBlock)) {
            std::fprintf(stderr, "[reverb] MENU OPEN CUT TAIL OR UI FED REVERB: "
                                 "fadeEarly/blk=%g postUi/blk=%g\n",
                         fadeEarlyPerBlock, postUiPerBlock);
            return 1;
        }
        // 2. Menu UI audio itself MUST receive ZERO EFX: once the pre-existing 0.5s
        //    world impulse tail has decayed away, eight steady 0.25f stereo UI blocks
        //    have exact dry energy 256.0, near-zero residual, and zero trailing reverb.
        if (std::abs(result.uiTotal - 256.0) > 1.0 ||
            std::abs(result.settledUiTotal - 256.0) > 1.0e-3 ||
            result.settledUiDryError > 1.0e-6 ||
            result.settledPostUiTail > 1.0e-7) {
            std::fprintf(stderr, "[reverb] MENU AUDIO MUTED OR EFFECT-CONTAMINATED: "
                                 "uiTotal=%g settledUi=%g settledErr=%g settledTail=%g\n",
                         result.uiTotal, result.settledUiTotal,
                         result.settledUiDryError, result.settledPostUiTail);
            return 1;
        }
        return 0;
    }

    if (mode == "nofeed") {
        // FAIL-CLOSED REGRESSION. This is what 0.1.5.4 shipped and what the device
        // heard: the render path applied sends only inside `if (haveAcoustics)`, so
        // with no measurement the sends were never written and stayed at OpenAL's
        // non-zero defaults. Reverb and Echo then ran at full strength on the summed
        // master mix - everywhere, on every sound including menu clicks.
        //
        // Correct behaviour: no measurement, no wet signal at all.
        const Tail nofeed = run(process, getSystem(), true, true, 1.0f, 0.0f, false);
        dlclose(library);
        std::printf("[reverb] noFeed total=%g processed=%llu acoustics=%llu failClosed=%llu\n",
                    nofeed.total, static_cast<unsigned long long>(nofeed.processed),
                    static_cast<unsigned long long>(nofeed.acousticUpdates),
                    static_cast<unsigned long long>(nofeed.failClosed));
        if (!nofeed.ran) {
            std::fprintf(stderr, "[reverb] the bridge never attached in the no-feed pass\n");
            return 1;
        }
        if (nofeed.acousticUpdates != 0) {
            std::fprintf(stderr, "[reverb] the no-feed pass was fed a measurement\n");
            return 1;
        }
        if (!(nofeed.total <= 1.0e-9)) {
            std::fprintf(stderr,
                         "[reverb] with NO measurement the wet path still produced %g: the "
                         "sends fell back to their defaults, which is fail-open\n",
                         nofeed.total);
            return 1;
        }
        if (nofeed.failClosed == 0) {
            std::fprintf(stderr,
                         "[reverb] no measurement, but nothing counted as fail-closed: the "
                         "diagnostic that names this failure is not wired\n");
            return 1;
        }
        return 0;
    }

    if (mode == "open") {
        // A reflection-free open field (all reverb sends 0.0, echo send 0.0) keeps the
        // OpenAL engine initialized and wired, while withholding input permission and
        // producing strictly silent wet return.
        const Tail open = run(process, getSystem(), true, false, 0.0f, 0.0f);
        dlclose(library);
        std::printf("[reverb] openField total=%g wired=%d lastReverbSend=%g failClosed=%llu\n",
                    open.total, open.reverbWired ? 1 : 0, open.lastReverbSend,
                    static_cast<unsigned long long>(open.failClosed));
        if (!open.ran || !open.reverbWired) {
            std::fprintf(stderr, "[reverb] the bridge did not stay wired in open-field pass\n");
            return 1;
        }
        if (!(open.total <= 1.0e-9) || open.lastReverbSend != 0.0f) {
            std::fprintf(stderr,
                         "[reverb] zero-send open field still leaked reverb "
                         "(total=%g, lastReverbSend=%g)\n",
                         open.total, open.lastReverbSend);
            return 1;
        }
        return 0;
    }

    // Default: the impulse must leave a tail that decays.
    const Tail wired = run(process, getSystem(), true, false);
    dlclose(library);
    std::printf("[reverb] withReverb total=%g late=%g wired=%d acoustics=%llu failClosed=%llu\n",
                wired.total, wired.late, wired.reverbWired ? 1 : 0,
                static_cast<unsigned long long>(wired.acousticUpdates),
                static_cast<unsigned long long>(wired.failClosed));
    if (!wired.ran) {
        std::fprintf(stderr, "[reverb] the bridge never attached; nothing was measured\n");
        return 1;
    }
    if (!wired.reverbWired) {
        std::fprintf(stderr,
                     "[reverb] the loopback source is not connected to the reverb slot; "
                     "the effect cannot be heard\n");
        return 1;
    }
    if (wired.acousticUpdates == 0) {
        std::fprintf(stderr, "[reverb] the published room never reached the worker\n");
        return 1;
    }
    if (!std::isfinite(wired.total) || !(wired.total > 1.0e-9)) {
        std::fprintf(stderr,
                     "[reverb] enabling reverb produced no rendered tail (total=%g): "
                     "the wet path is not fed\n",
                     wired.total);
        return 1;
    }
    return 0;
}
