// Comprehensive verification suite for OG 1.26.52 (0.1.9.7-spp-stage1):
//   1. Reverb & Echo downward pitch tracking (C4 -> C3 stepped drop, C4 -> C3 glide,
//      G3 -> C4 -> C3 phrase, steady C4 bit-exact unity, unpitched noise immunity,
//      24 kHz & 48 kHz OpenAL Soft loopback + live FmodMasterEfxBridge end-to-end).
//   2. "Water Drowning Effect" toggle (FeatureState, LauncherMenu symbol/state,
//      real-life underwater low-pass muffling & reduced loudness, dense-water zero
//      reverb & zero echo in both RoomAcousticController and FmodMasterEfxBridge).
//   3. Extreme anti-bug & crash-safety suite (AArch64 BlockSource vtable verifier,
//      7-byte Material singleton validator, circuit breaker on corrupt/unmapped ptrs,
//      dry-air containsMaterial auto-calibration, kelp/waterlogged vs open-door air
//      pocket, 1-block shallow puddle & surface-bobbing immunity, lava immunity,
//      teleport/respawn/world-exit/toggle-off instant clear, UI/menu bypass, 450 ms
//      self-healing audio watchdog, and NaN/Inf/denormal fuzzing).

#include "audio/FmodMasterEfxBridge.hpp"
#include "audio/FmodSourceTap.hpp"
#include "audio/OpenAlSoftEfx.hpp"
#include "bedrock/BedrockBlockWorld.hpp"
#include "bedrock/FeatureState.hpp"
#include "launcher/LauncherMenu.hpp"
#include "spr/RoomAcousticController.hpp"
#include "spzr/Version.hpp"

#if !defined(SPZR_NEWER_SUPPORT)
#include "audio/ReverbPitchFollower.hpp"
#include "audio/UnderwaterDrowningDsp.hpp"
#include "bedrock/WaterSubmersion.hpp"
#endif

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>
#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <thread>
#include <tuple>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool cond, const char* msg) {
    ++g_checks;
    if (!cond) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", msg);
    }
}

#if !defined(SPZR_NEWER_SUPPORT)

constexpr double kTwoPi = 6.2831853071795864769;
constexpr double kFreqC4 = 261.625565; // Middle C (C4)
constexpr double kFreqG3 = 195.997718; // G3
constexpr double kFreqC3 = 130.812783; // C3 (one full octave below C4)

// Band energy around a target frequency (+/- ~3.5%) via multi-bin Goertzel/DFT so
// slight room modal spreading is captured accurately.
double bandRmsAtFreq(const std::vector<float>& mono, int sampleRate,
                     std::size_t startFrame, std::size_t frameCount,
                     double centerHz) {
    if (startFrame >= mono.size()) return 0.0;
    const std::size_t n = std::min(frameCount, mono.size() - startFrame);
    if (n < 64) return 0.0;

    static constexpr std::array<double, 7> kDetunes{
        0.965, 0.978, 0.990, 1.000, 1.010, 1.022, 1.035};
    double peakMag = 0.0;
    for (double mult : kDetunes) {
        const double hz = centerHz * mult;
        const double w = kTwoPi * hz / static_cast<double>(sampleRate);
        double re = 0.0;
        double im = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            // Hann analysis window suppresses spectral sidelobes below -31 dB.
            const double win =
                0.5 * (1.0 - std::cos(kTwoPi * static_cast<double>(i) /
                                      static_cast<double>(n - 1)));
            const double s = static_cast<double>(mono[startFrame + i]) * win;
            const double ang = w * static_cast<double>(i);
            re += s * std::cos(ang);
            im -= s * std::sin(ang);
        }
        const double mag = (2.0 * std::sqrt(re * re + im * im)) / static_cast<double>(n);
        if (mag > peakMag) peakMag = mag;
    }
    return peakMag;
}

double signalRms(const float* interleaved, std::size_t samples) {
    if (samples == 0) return 0.0;
    double sq = 0.0;
    for (std::size_t i = 0; i < samples; ++i) {
        sq += static_cast<double>(interleaved[i]) * static_cast<double>(interleaved[i]);
    }
    return std::sqrt(sq / static_cast<double>(samples));
}

// Synthesizes a realistic harmonic musical/game tone (fundamental + warm 2nd & 3rd
// harmonics) with smooth attack/release envelope.
float harmonicSample(double& phase, double freqHz, int sampleRate, float amp) {
    const double s = 0.78 * std::sin(phase) +
                     0.16 * std::sin(2.0 * phase) +
                     0.06 * std::sin(3.0 * phase);
    phase += kTwoPi * freqHz / static_cast<double>(sampleRate);
    if (phase >= kTwoPi) phase -= kTwoPi;
    return static_cast<float>(s * static_cast<double>(amp));
}

struct ReverbTailRun {
    std::vector<float> wetMono;
    float minRatio = 1.0f;
    float tailRatio = 1.0f;
    float peakAbs = 0.0f;
    bool allFinite = true;
};

// Runs a dry stereo sequence through a real OpenAL Soft loopback EAX reverb + echo
// cave rig, with or without `ReverbPitchFollower`.
ReverbTailRun renderThroughOpenAlCave(const std::vector<float>& dryStereo,
                                      int dryActiveFrames, int sampleRate,
                                      bool enablePitchFollower, float decaySec = 4.5f) {
    using namespace sprbedrock;
    ReverbTailRun res{};
    const int totalFrames = static_cast<int>(dryStereo.size() / 2u);
    res.wetMono.assign(static_cast<std::size_t>(totalFrames), 0.0f);

    audio::OpenAlSoftEfx efx;
    expect(efx.initializeLoopback(sampleRate), "OpenAL loopback init for pitch test");
    ALCcontext* prev = efx.makeCurrent();
    auto renderSamples = reinterpret_cast<void (*)(ALCdevice*, ALCvoid*, ALCsizei)>(
        alcGetProcAddress(efx.device(), "alcRenderSamplesSOFT"));
    expect(renderSamples != nullptr, "alcRenderSamplesSOFT resolved");

    spr::SoundPhysicsConfig cfg;
    expect(efx.configureLoopbackVoicing(cfg), "configure loopback voicing");
    expect(efx.applyReverbShape(decaySec, 0.55f, 0.82f), "apply cave reverb shape");

    ALuint source = 0;
    ALuint mute = 0;
    alGenSources(1, &source);
    alGenFilters(1, &mute);
    alSourcei(source, AL_LOOPING, AL_FALSE);
    alSourcei(source, AL_SOURCE_RELATIVE, AL_TRUE);
    alFilteri(mute, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
    alFilterf(mute, AL_LOWPASS_GAIN, 0.0f);
    alFilterf(mute, AL_LOWPASS_GAINHF, 0.0f);
    expect(efx.wireLoopbackSource(source, 0.0f, 0.0f), "wire loopback source");

    spr::AcousticResult ac{};
    ac.evaluated = true;
    ac.sendGain = {0.55f, 0.65f, 0.75f, 0.72f};
    ac.sendCutoff = {0.88f, 0.86f, 0.84f, 0.80f};
    ac.echoSendGain = 0.16f;
    ac.echoDelay = 0.12f;
    ac.echoLrDelay = 0.09f;
    ac.echoDamping = 0.65f;
    ac.echoFeedback = 0.18f;
    ac.echoSpread = -0.35f;
    efx.applyLoopbackAcoustics(source, ac, 1.0f);
    alSourcei(source, AL_DIRECT_FILTER, static_cast<ALint>(mute));

    audio::ReverbPitchFollower follower{};
    follower.configure(sampleRate);

    constexpr int kBlock = 256;
    std::vector<ALuint> queued;
    std::vector<float> feed(kBlock * 2, 0.0f);
    std::vector<float> wet(kBlock * 2, 0.0f);

    for (int pos = 0; pos < totalFrames; pos += kBlock) {
        const int frames = std::min(kBlock, totalFrames - pos);
        ALint done = 0;
        alGetSourcei(source, AL_BUFFERS_PROCESSED, &done);
        while (done-- > 0 && !queued.empty()) {
            ALuint b = 0;
            alSourceUnqueueBuffers(source, 1, &b);
            if (b != 0) alDeleteBuffers(1, &b);
            queued.erase(queued.begin());
        }

        const bool active = pos < dryActiveFrames;
        if (active) {
            std::copy_n(dryStereo.data() + static_cast<std::size_t>(pos) * 2u,
                        static_cast<std::size_t>(frames) * 2u, feed.data());
            if (enablePitchFollower) {
                follower.prepareWetInput(feed.data(), frames, true);
            }
            ALuint buf = 0;
            alGenBuffers(1, &buf);
            alBufferData(buf, AL_FORMAT_STEREO_FLOAT32, feed.data(),
                         static_cast<ALsizei>(frames * 2 * sizeof(float)), sampleRate);
            alSourceQueueBuffers(source, 1, &buf);
            queued.push_back(buf);
            ALint st = 0;
            alGetSourcei(source, AL_SOURCE_STATE, &st);
            if (st != AL_PLAYING) alSourcePlay(source);
        } else {
            efx.applySilentSends(source);
            alSourcei(source, AL_DIRECT_FILTER, static_cast<ALint>(mute));
            if (enablePitchFollower) {
                follower.prepareWetInput(nullptr, frames, false);
            }
        }

        std::fill_n(wet.begin(), static_cast<std::size_t>(frames) * 2u, 0.0f);
        renderSamples(efx.device(), wet.data(), frames);

        if (enablePitchFollower) {
            const float wRms = static_cast<float>(
                signalRms(wet.data(), static_cast<std::size_t>(frames) * 2u));
            follower.processWetOutput(wet.data(), frames, wRms);
            res.minRatio = std::min(res.minRatio, follower.appliedRatio());
            if (pos >= dryActiveFrames + sampleRate / 4 &&
                pos < dryActiveFrames + sampleRate) {
                res.tailRatio = follower.appliedRatio();
            }
        }

        for (int f = 0; f < frames; ++f) {
            const float l = wet[static_cast<std::size_t>(f) * 2u];
            const float r = wet[static_cast<std::size_t>(f) * 2u + 1u];
            if (!std::isfinite(l) || !std::isfinite(r)) res.allFinite = false;
            res.peakAbs = std::max({res.peakAbs, std::abs(l), std::abs(r)});
            res.wetMono[static_cast<std::size_t>(pos + f)] = 0.5f * (l + r);
        }
    }

    alSourceStop(source);
    alSourcei(source, AL_DIRECT_FILTER, AL_FILTER_NULL);
    efx.applySilentSends(source);
    ALint queuedNow = 0;
    alGetSourcei(source, AL_BUFFERS_QUEUED, &queuedNow);
    while (queuedNow-- > 0) {
        ALuint b = 0;
        alSourceUnqueueBuffers(source, 1, &b);
        if (b != 0) alDeleteBuffers(1, &b);
    }
    alDeleteFilters(1, &mute);
    alDeleteSources(1, &source);
    efx.restoreCurrent(prev);
    efx.shutdown();
    return res;
}

void testSteppedAndGlidingC4ToC3(int sampleRate) {
    // 1) Stepped drop: 0.40 s of C4 (261.63 Hz) -> 0.35 s of C3 (130.81 Hz) -> 1.65 s tail.
    const int c4Frames = static_cast<int>(0.40 * sampleRate);
    const int c3Frames = static_cast<int>(0.35 * sampleRate);
    const int activeFrames = c4Frames + c3Frames;
    const int totalFrames = static_cast<int>(2.40 * sampleRate);
    std::vector<float> dry(static_cast<std::size_t>(totalFrames) * 2u, 0.0f);

    double phase = 0.0;
    for (int f = 0; f < activeFrames; ++f) {
        const double hz = (f < c4Frames) ? kFreqC4 : kFreqC3;
        float env = 0.32f;
        if (f < sampleRate / 100) {
            env *= static_cast<float>(f) / static_cast<float>(sampleRate / 100);
        } else if (f > activeFrames - sampleRate / 100) {
            env *= static_cast<float>(activeFrames - f) / static_cast<float>(sampleRate / 100);
        }
        const float s = harmonicSample(phase, hz, sampleRate, env);
        dry[static_cast<std::size_t>(f) * 2u] = s;
        dry[static_cast<std::size_t>(f) * 2u + 1u] = s;
    }

    const ReverbTailRun unshifted =
        renderThroughOpenAlCave(dry, activeFrames, sampleRate, false);
    const ReverbTailRun tracked =
        renderThroughOpenAlCave(dry, activeFrames, sampleRate, true);

    expect(tracked.allFinite, "stepped C4->C3 wet output is strictly finite");
    expect(tracked.minRatio >= 0.49f && tracked.minRatio <= 0.54f,
           "stepped C4->C3 tracks full-octave downward ratio (~0.50)");
    expect(tracked.tailRatio >= 0.49f && tracked.tailRatio <= 0.54f,
           "stepped C4->C3 holds ~0.50 ratio across continuing reverb tail");

    // During initial C4 (0.12..0.36 s), reverb fundamental must match OG C4.
    const auto s0 = static_cast<std::size_t>(0.12 * sampleRate);
    const auto w0 = static_cast<std::size_t>(0.24 * sampleRate);
    const double onsetC4 = bandRmsAtFreq(tracked.wetMono, sampleRate, s0, w0, kFreqC4);
    const double onsetC3 = bandRmsAtFreq(tracked.wetMono, sampleRate, s0, w0, kFreqC3);
    expect(onsetC4 > onsetC3 * 3.0, "during C4 segment, reverb matches OG C4 pitch");

    // During continuing tail after sound stops (0.85..1.85 s):
    //   - Unshifted LTI reverb has strong lingering C4 ("C4 -> C4" bug).
    //   - Tracked reverb pulls that C4 tail down into C3 so C3 dominates cleanly!
    const auto sTail = static_cast<std::size_t>(0.85 * sampleRate);
    const auto wTail = static_cast<std::size_t>(1.00 * sampleRate);
    const double baseTailC3 = bandRmsAtFreq(unshifted.wetMono, sampleRate, sTail, wTail, kFreqC3);
    const double baseTailC4 = bandRmsAtFreq(unshifted.wetMono, sampleRate, sTail, wTail, kFreqC4);
    const double fixTailC3 = bandRmsAtFreq(tracked.wetMono, sampleRate, sTail, wTail, kFreqC3);
    const double fixTailC4 = bandRmsAtFreq(tracked.wetMono, sampleRate, sTail, wTail, kFreqC4);

    const double baseRatio = baseTailC3 / std::max(baseTailC4, 1.0e-9);
    const double fixRatio = fixTailC3 / std::max(fixTailC4, 1.0e-9);
    std::printf("  [%d Hz stepped C4->C3 tail] unshifted C3/C4=%.2f | tracked C3/C4=%.2f "
                "(tailRatio=%.3f)\n",
                sampleRate, baseRatio, fixRatio, tracked.tailRatio);
    expect(fixTailC3 > 1.0e-4, "continuing C3 reverb tail remains clearly audible");
    expect(fixTailC3 > fixTailC4 * 2.5,
           "continuing reverb tail after C4->C3 is dominated by OG C3 (not C4)");
    expect(fixRatio > baseRatio * 2.5,
           "pitch follower strongly shifts C3/C4 tail dominance vs unshifted reverb");

    // 2) Continuous downward glide C4 (261.63 Hz) -> C3 (130.81 Hz) over 0.65 s + 1.4 s tail.
    const int glideFrames = static_cast<int>(0.65 * sampleRate);
    const int glideTotal = static_cast<int>(2.10 * sampleRate);
    std::vector<float> glideDry(static_cast<std::size_t>(glideTotal) * 2u, 0.0f);
    phase = 0.0;
    for (int f = 0; f < glideFrames; ++f) {
        const double u = static_cast<double>(f) / static_cast<double>(glideFrames);
        // Hold C4 briefly for 0.15 s, then glide logarithmically down to C3 and hold 0.12 s.
        const double t = std::clamp((u - 0.23) / 0.58, 0.0, 1.0);
        const double hz = kFreqC4 * std::pow(0.5, t);
        const float s = harmonicSample(phase, hz, sampleRate, 0.30f);
        glideDry[static_cast<std::size_t>(f) * 2u] = s;
        glideDry[static_cast<std::size_t>(f) * 2u + 1u] = s;
    }
    const ReverbTailRun glideTracked =
        renderThroughOpenAlCave(glideDry, glideFrames, sampleRate, true);
    expect(glideTracked.allFinite, "gliding C4->C3 output finite");
    expect(glideTracked.tailRatio >= 0.49f && glideTracked.tailRatio <= 0.55f,
           "gliding C4->C3 settles at ~0.50 (C3) for continuing tail");
    const double glideTailC3 = bandRmsAtFreq(
        glideTracked.wetMono, sampleRate,
        static_cast<std::size_t>(0.75 * sampleRate),
        static_cast<std::size_t>(0.95 * sampleRate), kFreqC3);
    const double glideTailC4 = bandRmsAtFreq(
        glideTracked.wetMono, sampleRate,
        static_cast<std::size_t>(0.75 * sampleRate),
        static_cast<std::size_t>(0.95 * sampleRate), kFreqC4);
    std::printf("  [%d Hz glide C4->C3 tail] tracked C3/C4=%.2f (tailRatio=%.3f)\n",
                sampleRate, glideTailC3 / std::max(glideTailC4, 1.0e-9),
                glideTracked.tailRatio);
    expect(glideTailC3 > glideTailC4 * 2.5,
           "continuing tail of C4->C3 downward glide rings at true C3 fundamental");
}

void testSteadyPitchAndNoiseImmunity() {
    constexpr int kRate = 48000;
    // 1) Steady single C4 note: must remain at exact ratio 1.0 (bit-exact bypass).
    const int active = static_cast<int>(0.50 * kRate);
    const int total = static_cast<int>(1.50 * kRate);
    std::vector<float> steady(static_cast<std::size_t>(total) * 2u, 0.0f);
    double phase = 0.0;
    for (int f = 0; f < active; ++f) {
        const float s = harmonicSample(phase, kFreqC4, kRate, 0.30f);
        steady[static_cast<std::size_t>(f) * 2u] = s;
        steady[static_cast<std::size_t>(f) * 2u + 1u] = s;
    }
    const ReverbTailRun rSteady = renderThroughOpenAlCave(steady, active, kRate, true);
    expect(rSteady.minRatio > 0.995f && rSteady.tailRatio > 0.995f,
           "steady C4 note stays at exact 1.0 ratio (zero detuning)");
    const double c4 = bandRmsAtFreq(
        rSteady.wetMono, kRate, static_cast<std::size_t>(0.6 * kRate),
        static_cast<std::size_t>(0.6 * kRate), kFreqC4);
    const double c3 = bandRmsAtFreq(
        rSteady.wetMono, kRate, static_cast<std::size_t>(0.6 * kRate),
        static_cast<std::size_t>(0.6 * kRate), kFreqC3);
    expect(c4 > c3 * 5.0, "steady C4 tail preserves exact OG C4 fundamental");

    // 2) Ascending-then-descending G3 -> C4 -> C3: climbs cleanly at 1.0, then drops to C3!
    sprbedrock::audio::ReverbPitchFollower pf{};
    pf.configure(kRate);
    std::vector<float> blk(512, 0.0f);
    std::vector<float> wetBlk(512, 0.0f);
    auto feedTone = [&](double hz, double seconds, float wetRms) {
        const int blocks = static_cast<int>((seconds * kRate) / 256.0);
        for (int b = 0; b < blocks; ++b) {
            for (int f = 0; f < 256; ++f) {
                const float s = harmonicSample(phase, hz, kRate, 0.28f);
                blk[static_cast<std::size_t>(f) * 2u] = s;
                blk[static_cast<std::size_t>(f) * 2u + 1u] = s;
                wetBlk[static_cast<std::size_t>(f) * 2u] = s * 0.2f;
                wetBlk[static_cast<std::size_t>(f) * 2u + 1u] = s * 0.2f;
            }
            pf.prepareWetInput(blk.data(), 256, true);
            pf.processWetOutput(wetBlk.data(), 256, wetRms);
        }
    };
    feedTone(kFreqG3, 0.30, 0.04f);
    expect(pf.appliedRatio() > 0.99f, "G3 onset stays at unity 1.0");
    feedTone(kFreqC4, 0.35, 0.05f);
    expect(pf.appliedRatio() > 0.99f, "G3->C4 ascent stays at unity 1.0 (never sharp)");
    expect(std::abs(pf.anchorHz() - static_cast<float>(kFreqC4)) < 8.0f,
           "anchor follows upward climb to C4");
    feedTone(kFreqC3, 0.35, 0.05f);
    expect(pf.appliedRatio() >= 0.49f && pf.appliedRatio() <= 0.54f,
           "subsequent C4->C3 drop shifts wet ratio cleanly to ~0.50");

    // After tail decays to silence, a fresh C4 note re-anchors cleanly at 1.0.
    for (int b = 0; b < 90; ++b) {
        std::fill(wetBlk.begin(), wetBlk.end(), 0.0f);
        pf.prepareWetInput(nullptr, 256, false);
        pf.processWetOutput(wetBlk.data(), 256, 0.0f);
    }
    expect(std::abs(pf.appliedRatio() - 1.0f) < 0.01f,
           "pitch follower resets cleanly to 1.0 after tail finishes decaying");
    feedTone(kFreqC4, 0.25, 0.04f);
    expect(std::abs(pf.appliedRatio() - 1.0f) < 0.005f,
           "next fresh C4 sound plays at exact unity 1.0");

    // 3) Unpitched broadband footsteps / pseudo-random noise never trigger false pitch drops.
    pf.reset();
    std::uint32_t rng = 0x12345678u;
    float minNoiseRatio = 1.0f;
    for (int b = 0; b < 120; ++b) {
        for (int f = 0; f < 256; ++f) {
            rng = rng * 1664525u + 1013904223u;
            const float n =
                (static_cast<float>((rng >> 8) & 0xFFFFu) / 32768.0f - 1.0f) * 0.25f;
            blk[static_cast<std::size_t>(f) * 2u] = n;
            blk[static_cast<std::size_t>(f) * 2u + 1u] = n;
            wetBlk[static_cast<std::size_t>(f) * 2u] = n * 0.1f;
            wetBlk[static_cast<std::size_t>(f) * 2u + 1u] = n * 0.1f;
        }
        pf.prepareWetInput(blk.data(), 256, true);
        pf.processWetOutput(wetBlk.data(), 256, 0.03f);
        minNoiseRatio = std::min(minNoiseRatio, pf.appliedRatio());
    }
    expect(minNoiseRatio == 1.0f,
           "unpitched broadband footsteps/noise never trigger false pitch shifting");
}

void testUnderwaterDrowningDsp() {
    using sprbedrock::audio::UnderwaterDrowningDsp;

    // Verify at both Android Bedrock's native 24 kHz and 48 kHz, plus mono/stereo/5.1.
    for (int sr : {24000, 48000}) {
        UnderwaterDrowningDsp dsp{};

        // 1) Dry land bit-exactness: 0.000000 difference.
        std::vector<float> dryIn(512 * 2, 0.0f);
        for (std::size_t i = 0; i < dryIn.size(); ++i) {
            dryIn[i] = 0.4f * std::sin(0.17f * static_cast<float>(i));
        }
        std::vector<float> dryOut = dryIn;
        const float d0 = dsp.processDry(dryOut.data(), 512, 2, sr, false, false);
        expect(d0 == 0.0f, "dry land submersion is exact 0.0");
        float maxDryDiff = 0.0f;
        for (std::size_t i = 0; i < dryIn.size(); ++i) {
            maxDryDiff = std::max(maxDryDiff, std::abs(dryOut[i] - dryIn[i]));
        }
        expect(maxDryDiff == 0.0f, "dry land passes through bit-exact (0.0f diff)");

        // 2) Dive transition click-freedom + full submerged muffling & lowered loudness.
        double phLow = 0.0, phHigh = 0.0;
        float prevSample = 0.0f;
        float maxStep = 0.0f;
        const int settleBlocks = static_cast<int>((0.65 * sr) / 256.0);
        std::vector<float> block(256 * 2, 0.0f);
        for (int b = 0; b < settleBlocks; ++b) {
            for (int f = 0; f < 256; ++f) {
                const float s = static_cast<float>(0.35 * std::sin(phLow));
                phLow += kTwoPi * 160.0 / sr;
                block[static_cast<std::size_t>(f) * 2u] = s;
                block[static_cast<std::size_t>(f) * 2u + 1u] = s;
            }
            dsp.processDry(block.data(), 256, 2, sr, true, false);
            for (int f = 0; f < 256; ++f) {
                const float cur = block[static_cast<std::size_t>(f) * 2u];
                if (b > 0 || f > 0) {
                    maxStep = std::max(maxStep, std::abs(cur - prevSample));
                }
                prevSample = cur;
            }
        }
        expect(dsp.submersion() > 0.99f, "reaches full submersion smoothly");
        expect(maxStep < 0.08f, "dive immersion envelope is completely click-free");
        expect(UnderwaterDrowningDsp::wetDensityScale(dsp.submersion()) <= 1.0e-5f,
               "dense water suppresses reverb/echo wet scale to zero at full submersion");

        // Compare submerged steady-state response at 150 Hz (warm low bass) vs 3500 Hz (treble).
        auto measureToneGain = [&](double hz) {
            double ph = 0.0;
            double inSq = 0.0, outSq = 0.0;
            for (int b = 0; b < 32; ++b) {
                for (int f = 0; f < 256; ++f) {
                    const float x = static_cast<float>(0.40 * std::sin(ph));
                    ph += kTwoPi * hz / sr;
                    block[static_cast<std::size_t>(f) * 2u] = x;
                    block[static_cast<std::size_t>(f) * 2u + 1u] = x;
                    if (b >= 8) inSq += static_cast<double>(x) * x;
                }
                dsp.processDry(block.data(), 256, 2, sr, true, false);
                if (b >= 8) {
                    for (int f = 0; f < 256; ++f) {
                        const float y = block[static_cast<std::size_t>(f) * 2u];
                        outSq += static_cast<double>(y) * y;
                    }
                }
            }
            return std::sqrt(outSq / std::max(inSq, 1.0e-12));
        };
        (void)phHigh;
        const double gBass = measureToneGain(140.0);
        const double gMid = measureToneGain(1200.0);
        const double gTreble = measureToneGain(3800.0);
        std::printf("  [%d Hz underwater muffle] 140Hz=%.3f (%.1fdB), 1.2kHz=%.3f (%.1fdB), "
                    "3.8kHz=%.3f (%.1fdB)\n",
                    sr, gBass, 20.0 * std::log10(std::max(gBass, 1e-9)),
                    gMid, 20.0 * std::log10(std::max(gMid, 1e-9)),
                    gTreble, 20.0 * std::log10(std::max(gTreble, 1e-9)));
        expect(gBass > 0.34 && gBass < 0.52,
               "underwater bass is warm, audible, and lowered to real-life level (~-7 dB)");
        expect(gMid < gBass * 0.14,
               "underwater upper-mids are realistically muffled (> 17 dB below bass)");
        expect(gTreble < gBass * 0.015,
               "underwater treble is deeply muffled (> 36 dB below bass)");

        // 3) Fast clear (menu open / toggle OFF) recovers to exact 0.0 bit-exact passthrough.
        for (int b = 0; b < 16; ++b) {
            std::copy(dryIn.begin(), dryIn.begin() + 512, block.begin());
            dsp.processDry(block.data(), 256, 2, sr, false, true);
        }
        expect(dsp.submersion() == 0.0f, "fast clear converges to exact 0.0 submersion");
        dryOut = dryIn;
        dsp.processDry(dryOut.data(), 512, 2, sr, false, false);
        expect(dryOut == dryIn, "post-underwater audio returns to exact bit-for-bit equality");

        // 4) NaN / Inf / huge spike / 6-channel surround & 16-channel safety.
        std::vector<float> surround(128 * 6, 0.25f);
        surround[3] = std::numeric_limits<float>::quiet_NaN();
        surround[9] = std::numeric_limits<float>::infinity();
        surround[15] = -5000.0f;
        dsp.processDry(surround.data(), 128, 6, sr, true, false);
        bool allFinite = true;
        for (float v : surround) {
            if (!std::isfinite(v) || std::abs(v) > 4.5f) allFinite = false;
        }
        expect(allFinite, "5.1 surround + NaN/Inf/spike input stays strictly finite & bounded");

        std::vector<float> wide(32 * 16, 0.3f);
        const std::vector<float> wideRef = wide;
        expect(dsp.processDry(wide.data(), 32, 16, sr, true, false) == 0.0f &&
                   wide == wideRef,
               "unsupported >8 channel layout fails safely open to untouched dry audio");
    }

    // 5) Heartbeat watchdog authorization tests.
    constexpr std::uint64_t t0 = 10'000'000'000ULL;
    expect(UnderwaterDrowningDsp::isSubmersionAuthorized(true, false, t0, t0 + 16'000'000ULL),
           "fresh heartbeat authorizes submersion");
    expect(!UnderwaterDrowningDsp::isSubmersionAuthorized(true, true, t0, t0 + 16'000'000ULL),
           "UI/menu gate unconditionally suppresses underwater muffling");
    expect(!UnderwaterDrowningDsp::isSubmersionAuthorized(
               true, false, t0, t0 + UnderwaterDrowningDsp::kHeartbeatTimeoutNs + 1ULL),
           "stale heartbeat (>450 ms) automatically self-clears underwater muffling");
    expect(!UnderwaterDrowningDsp::isSubmersionAuthorized(true, false, 0, t0),
           "zero heartbeat never authorizes underwater muffling");
    expect(!UnderwaterDrowningDsp::isSubmersionAuthorized(true, false, t0, t0 - 1ULL),
           "clock regression fails closed to dry");
}

void testWaterSubmersionSafetyAndWorldScenarios() {
    using namespace sprbedrock;
    using namespace sprbedrock::bedrock;

    // 1) Feature toggle & ModMenu registration state (100x toggle cycle).
    auto& fs = FeatureState::instance();
    expect(fs.get().waterDrowning, "Water Drowning Effect defaults to enabled on OG 1.26.52");
    expect(spzr::launcher::configValue("spzr.water_drowning", "", false),
           "launcher configValue reports spzr.water_drowning enabled");
    for (int i = 0; i < 100; ++i) {
        const bool on = (i % 2) == 1;
        fs.setWaterDrowning(on);
        expect(fs.get().waterDrowning == on &&
                   spzr::launcher::configValue("spzr.water_drowning", "", !on) == on,
               "Water Drowning Effect tracks repeated toggle cycles");
    }
    fs.setWaterDrowning(true);

    // 2) 7-byte Bedrock Material singleton validator checks.
    const std::uint8_t validAir[7]{0, 1, 0, 0, 0, 0, 0};
    const std::uint8_t validWater[7]{5, 1, 1, 0, 1, 0, 0};
    const std::uint8_t validLava[7]{6, 1, 1, 0, 1, 0, 1};
    const std::uint8_t validBubble[7]{18, 1, 1, 0, 0, 0, 0};
    const std::uint8_t validPlant[7]{8, 1, 0, 0, 0, 0, 0};
    const std::uint8_t validStone[7]{23, 0, 0, 1, 1, 1, 0};
    const std::uint8_t validSnow[7]{14, 0, 0, 0, 1, 0, 0};
    const std::uint8_t validPortal[7]{16, 1, 0, 0, 0, 0, 0};
    const std::uint8_t badType[7]{26, 0, 0, 0, 0, 0, 0};
    const std::uint8_t badBool[7]{5, 1, 2, 0, 1, 0, 0};
    const std::uint8_t badSolidWater[7]{5, 1, 1, 0, 1, 1, 0};
    const std::uint8_t badHotWater[7]{5, 1, 1, 0, 1, 0, 1};
    const std::uint8_t badDryWater[7]{5, 1, 0, 0, 1, 0, 0};
    const std::uint8_t badLiquidAir[7]{0, 1, 1, 0, 0, 0, 0};

    expect(water52::isValidMaterialBytes(validAir) &&
               !water52::isPureWaterMaterial(validAir) &&
               water52::isDryNonWaterloggableMaterial(validAir),
           "Air material validated and marked non-waterloggable");
    expect(water52::isPureWaterMaterial(validWater), "Water material accepted");
    expect(water52::isValidMaterialBytes(validLava) &&
               !water52::isPureWaterMaterial(validLava) &&
               water52::isDryNonWaterloggableMaterial(validLava),
           "Lava material validated and rejected as water");
    expect(water52::isBubbleColumnMaterial(validBubble), "Bubble column material accepted");
    expect(water52::isValidMaterialBytes(validPlant) &&
               !water52::isPureWaterMaterial(validPlant) &&
               !water52::isDryNonWaterloggableMaterial(validPlant),
           "Plant material eligible for calibrated waterlogging check");
    expect(!water52::isValidMaterialBytes(badType), "out-of-range MaterialType rejected");
    expect(!water52::isValidMaterialBytes(badBool), "non-{0,1} bool byte rejected");
    expect(!water52::isValidMaterialBytes(badSolidWater), "solid+liquid contradiction rejected");
    expect(!water52::isValidMaterialBytes(badHotWater), "superHot water contradiction rejected");
    expect(!water52::isValidMaterialBytes(badDryWater), "non-liquid water contradiction rejected");
    expect(!water52::isValidMaterialBytes(badLiquidAir), "liquid air contradiction rejected");

    // 3) Read-only AArch64 BlockSource vtable verifier tests (all Clang patterns + rejections).
    {
        std::map<std::uintptr_t, std::uint32_t> code;
        std::array<std::uintptr_t, 67> vtbl{};
        auto emit = [&](std::uintptr_t base, std::initializer_list<std::uint32_t> words) {
            std::uintptr_t p = base;
            for (std::uint32_t w : words) {
                code[p] = w;
                p += 4u;
            }
        };
        constexpr std::uintptr_t kFnGetBlock = 0x100100u;
        constexpr std::uintptr_t kFnContainsAny = 0x100200u;
        constexpr std::uintptr_t kFnContainsMat = 0x100300u;
        constexpr std::uintptr_t kFnGetMatPos = 0x100400u;
        constexpr std::uintptr_t kFnGetMatXyz = 0x100500u;
        constexpr std::uintptr_t kFnSolidPos = 0x100600u;
        constexpr std::uintptr_t kFnSolidXyz = 0x100700u;

        // Standard prologues:
        emit(kFnGetBlock, {0xA9BF7BFDu, 0x910003FDu, 0xD65F03C0u});
        emit(kFnContainsAny, {0xA9BC7BFDu, 0x910003FDu, 0xD65F03C0u});
        emit(kFnContainsMat, {0xA9BB7BFDu, 0x910003FDu, 0xD65F03C0u});
        // Real 1.26.52 BlockSource::isSolidBlockingBlock(BlockPos const&) thunk -> slot 55:
        emit(kFnSolidPos, {0xF9400009u, 0xB9400823u, 0x29400028u,
                           0xF940DD24u, 0x2A0803E1u, 0xD61F0080u});
        emit(kFnSolidXyz, {0xA9BF7BFDu, 0x910003FDu, 0xD65F03C0u});
        // Pattern A: getMaterial(BlockPos const&) tail-calls vtable[13] (+0x68):
        emit(kFnGetMatPos, {0xF9400009u, 0xB9400823u, 0x29400028u,
                            0xF9403524u, 0x2A0803E1u, 0xD61F0080u});
        emit(kFnGetMatXyz, {0xA9BF7BFDu, 0x910003FDu, 0xD65F03C0u});

        for (std::size_t i = 0; i < vtbl.size(); ++i) vtbl[i] = 0x101000u + i * 16u;
        vtbl[water52::kSlotGetBlockPos] = kFnGetBlock;
        vtbl[water52::kSlotContainsAnyLiquid] = kFnContainsAny;
        vtbl[water52::kSlotContainsMaterial] = kFnContainsMat;
        vtbl[water52::kSlotGetMaterialPos] = kFnGetMatPos;
        vtbl[water52::kSlotGetMaterialXyz] = kFnGetMatXyz;
        vtbl[water52::kSlotIsSolidBlockingPos] = kFnSolidPos;
        vtbl[water52::kSlotIsSolidBlockingXyz] = kFnSolidXyz;

        auto readSlot = [&](std::size_t s, std::uintptr_t& out) noexcept {
            if (s >= vtbl.size()) return false;
            out = vtbl[s];
            return true;
        };
        auto readWord = [&](std::uintptr_t a, std::uint32_t& out) noexcept {
            const auto it = code.find(a);
            if (it == code.end()) return false;
            out = it->second;
            return true;
        };
        auto codeOk = [](std::uintptr_t a) noexcept {
            return a >= 0x100000u && a < 0x200000u && (a & 3u) == 0u;
        };

        const auto okA =
            water52::verifyBlockSourceWaterSlots(kFnSolidPos, readSlot, readWord, codeOk);
        expect(okA.getMaterialVerified && okA.getMaterialPosFn == kFnGetMatPos &&
                   okA.containsMaterialCandidate && okA.containsMaterialFn == kFnContainsMat,
               "Pattern A (slot 12 -> slot 13 thunk) verified cleanly");

        // Pattern B: slot 12 calls vtable[2] (+0x10), slot 13 calls non-virtual getBlock,
        // both return `*(*(x0 + 0x60) + 0x158)` (Block::getMaterial() epilogue).
        emit(kFnGetMatPos, {0xA9BF7BFDu, 0xF9400008u, 0xF9400908u, 0xD63F0100u,
                            0xF9403008u, 0xF940AD00u, 0xA8C17BFDu, 0xD65F03C0u});
        emit(kFnGetMatXyz, {0xA9BF7BFDu, 0x94000100u,
                            0xF9403009u, 0xF940AD20u, 0xA8C17BFDu, 0xD65F03C0u});
        const auto okB =
            water52::verifyBlockSourceWaterSlots(kFnSolidPos, readSlot, readWord, codeOk);
        expect(okB.getMaterialVerified,
               "Pattern B (Block::getMaterial double-deref epilogue) verified cleanly");

        // Rejection tests: shifted solid slot, wrong dispatch, bare RET stub.
        const auto badAnchor =
            water52::verifyBlockSourceWaterSlots(0x199900u, readSlot, readWord, codeOk);
        expect(!badAnchor.getMaterialVerified, "shifted/mismatched BlockSource vtable rejected");

        emit(kFnGetMatPos, {0xD65F03C0u, 0xD65F03C0u});
        const auto badStub =
            water52::verifyBlockSourceWaterSlots(kFnSolidPos, readSlot, readWord, codeOk);
        expect(!badStub.getMaterialVerified, "bare RET stub at slot 12 rejected");

        // Unrelated method at slot 12 calling slot 41 (+0x148 = getChunkAt) rejected.
        emit(kFnGetMatPos, {0xF9400008u, 0xF940A508u, 0xD61F0100u});
        emit(kFnGetMatXyz, {0xF9400008u, 0xF940A908u, 0xD61F0100u});
        const auto badWrongSlot =
            water52::verifyBlockSourceWaterSlots(kFnSolidPos, readSlot, readWord, codeOk);
        expect(!badWrongSlot.getMaterialVerified, "unrelated vtable dispatch at slot 12 rejected");
    }

    // 4) Full BedrockBlockWorld Minecraft scenario & fault-injection matrix.
    struct FakeRegion {
        const std::uint8_t* air = nullptr;
        const std::uint8_t* water = nullptr;
        const std::uint8_t* lava = nullptr;
        const std::uint8_t* bubble = nullptr;
        const std::uint8_t* plant = nullptr;
        const std::uint8_t* stone = nullptr;
        const std::uint8_t* snow = nullptr;
        const std::uint8_t* portal = nullptr;
        const void* injectPtr = nullptr;
        bool injectBad = false;
        bool injectBadContains = false;
    } fake{validAir, validWater, validLava, validBubble,
           validPlant, validStone, validSnow, validPortal, nullptr, false, false};

    // World map:
    //   (0, 62, 0): 1-block-deep puddle (y=62 water, y=63 air)
    //   (5, 55..62, 0): deep ocean (surface at 62.8889)
    //   (6, 58, 0): underwater kelp (plant + waterlogged)
    //   (7, 58, 0): underwater open wooden door air pocket (plant/nonsolid, NOT waterlogged)
    //   (8, 58, 0): underwater bubble column
    //   (9, 63, 0): dry land tall grass (plant, NOT waterlogged)
    //   (10, 62, 0): lava pool
    //   (11, 62, 0): powder snow
    //   (12, 62, 0): nether portal
    //   (13, 62, 0): solid stone block
    static FakeRegion* s_fake = nullptr;
    s_fake = &fake;

    const auto solidFn = +[](void*, const std::int32_t* p) -> bool {
        if (p[1] <= 54) return true;
        return (p[0] == 13 && p[1] == 62 && p[2] == 0);
    };
    const auto getMatFn = +[](const void*, const std::int32_t* p) -> const void* {
        if (s_fake->injectBad) return s_fake->injectPtr;
        const int x = p[0], y = p[1], z = p[2];
        if (y <= 54) return s_fake->stone;
        if (x == 0 && y == 62 && z == 0) return s_fake->water;
        if (x == 5 && y >= 55 && y <= 62 && z == 0) return s_fake->water;
        if (x == 6 && y == 58 && z == 0) return s_fake->plant;  // kelp
        if (x == 7 && y == 58 && z == 0) return s_fake->plant;  // open door air pocket
        if (x == 8 && y == 58 && z == 0) return s_fake->bubble; // bubble column
        if (x == 9 && y == 63 && z == 0) return s_fake->plant;  // dry tall grass
        if (x == 10 && y == 62 && z == 0) return s_fake->lava;
        if (x == 11 && y == 62 && z == 0) return s_fake->snow;
        if (x == 12 && y == 62 && z == 0) return s_fake->portal;
        if (x == 13 && y == 62 && z == 0) return s_fake->stone;
        return s_fake->air;
    };
    const auto containsMatFn = +[](const void*, const void* rawBox,
                                   std::uint32_t matType) -> std::uint32_t {
        if (s_fake->injectBadContains) return 42u; // corrupted non-bool register
        if (matType != water52::kMaterialWater) return 0u;
        water52::NativeAABB box{};
        std::memcpy(&box, rawBox, sizeof(box));
        const double cy = 0.5 * (static_cast<double>(box.minY) + static_cast<double>(box.maxY));
        const int x = static_cast<int>(std::floor(0.5 * (box.minX + box.maxX)));
        const int y = static_cast<int>(std::floor(cy));
        const int z = static_cast<int>(std::floor(0.5 * (box.minZ + box.maxZ)));
        if (z != 0) return 0u;
        if (x == 0 && y == 62) return (cy - 62.0 <= water52::kSourceWaterSurfaceFraction) ? 1u : 0u;
        if (x == 5 && y >= 55 && y <= 61) return 1u;
        if (x == 5 && y == 62) return (cy - 62.0 <= water52::kSourceWaterSurfaceFraction) ? 1u : 0u;
        if (x == 6 && y == 58) return 1u; // waterlogged kelp!
        if (x == 7 && y == 58) return 0u; // underwater door air pocket!
        return 0u;
    };

    BedrockBlockWorld world;
    world.bind(&fake, solidFn, std::this_thread::get_id(), 0.75f);
    world.bindVerifiedWaterForTest(getMatFn, containsMatFn);
    world.setWaterDrowningEnabled(true);

    expect(!world.isEarSubmergedInWater({2.5, 64.62, 0.5}), "dry land air -> dry");
    expect(!world.isEarSubmergedInWater({9.5, 63.62, 0.5}), "dry tall grass/flowers -> dry");
    expect(!world.isEarSubmergedInWater({0.5, 63.62, 0.5}),
           "standing in 1-block puddle (feet wet, head in air) -> dry");
    expect(!world.isEarSubmergedInWater({0.5, 63.27, 0.5}),
           "sneaking in 1-block puddle (head still in air) -> dry");
    expect(world.isEarSubmergedInWater({0.5, 62.45, 0.5}),
           "swimming underwater inside 1-block water -> submerged");
    expect(!world.isEarSubmergedInWater({5.5, 62.94, 0.5}),
           "treading ocean surface with eyes above 8/9 water level -> dry");
    expect(world.isEarSubmergedInWater({5.5, 62.70, 0.5}),
           "dipping eyes below 8/9 ocean surface -> submerged");
    expect(world.isEarSubmergedInWater({5.5, 58.62, 0.5}), "deep ocean -> submerged");
    expect(world.isEarSubmergedInWater({6.5, 58.62, 0.5}), "underwater kelp/waterlogged -> submerged");
    expect(!world.isEarSubmergedInWater({7.5, 58.62, 0.5}),
           "open wooden door air pocket underwater -> crisp dry air");
    expect(world.isEarSubmergedInWater({8.5, 58.62, 0.5}), "underwater bubble column -> submerged");
    expect(!world.isEarSubmergedInWater({10.5, 62.50, 0.5}), "lava -> NOT water drowning");
    expect(!world.isEarSubmergedInWater({11.5, 62.50, 0.5}), "powder snow -> NOT water drowning");
    expect(!world.isEarSubmergedInWater({12.5, 62.50, 0.5}), "nether portal -> NOT water drowning");
    expect(!world.isEarSubmergedInWater({13.5, 62.50, 0.5}), "solid stone -> NOT water drowning");

    // Toggle OFF immediately disables water reporting even deep in the ocean.
    world.setWaterDrowningEnabled(false);
    expect(!world.isEarSubmergedInWater({5.5, 58.62, 0.5}) && !world.water({5, 58, 0}),
           "toggling Water Drowning Effect OFF immediately reports dry everywhere");
    world.setWaterDrowningEnabled(true);
    expect(world.isEarSubmergedInWater({5.5, 58.62, 0.5}),
           "toggling Water Drowning Effect back ON immediately re-detects deep ocean");

    // Wrong-thread safety: calling from a non-game thread strictly returns false.
    bool wrongThreadRes = true;
    std::thread([&] { wrongThreadRes = world.isEarSubmergedInWater({5.5, 58.62, 0.5}); }).join();
    expect(!wrongThreadRes, "off-thread water query strictly fails closed without calling engine");

    // Non-bool containsMaterial return auto-disables slot 9 while pure water stays working.
    fake.injectBadContains = true;
    expect(!world.isEarSubmergedInWater({6.5, 58.62, 0.5}),
           "corrupted containsMaterial return immediately self-disables");
    expect(world.isEarSubmergedInWater({5.5, 58.62, 0.5}),
           "pure water detection still operates safely via verified getMaterial");
    fake.injectBadContains = false;

    // Unmapped/corrupt Material pointer (0x4) NEVER SIGSEGVs and trips circuit breaker!
    fake.injectBad = true;
    fake.injectPtr = reinterpret_cast<const void*>(std::uintptr_t{0x4u});
    expect(!world.isEarSubmergedInWater({5.5, 58.62, 0.5}),
           "unmapped Material pointer (0x4) caught fault-free without SIGSEGV");
    expect(world.waterCircuitTripped() && !world.waterQueryAvailable(),
           "safety circuit breaker trips immediately on invalid Material pointer");
    fake.injectBad = false;
    expect(!world.isEarSubmergedInWater({5.5, 58.62, 0.5}),
           "tripped circuit breaker stays fail-closed until a clean region rebind");

    // Hysteresis + teleport/respawn test.
    water52::SubmersionDebouncer deb{};
    expect(!deb.observe(true, true, {5.5, 58.62, 0.5}), "single-tick splash waits for frame 2");
    expect(deb.observe(true, true, {5.5, 58.60, 0.5}), "2nd consecutive frame confirms submersion");
    expect(deb.observe(true, false, {5.5, 62.90, 0.5}), "single-tick surface bob does not flicker");
    expect(!deb.observe(true, false, {5.5, 62.95, 0.5}), "2nd dry frame confirms surfacing");
    (void)deb.observe(true, true, {5.5, 58.0, 0.5});
    expect(deb.observe(true, true, {5.5, 58.0, 0.5}), "re-submerged");
    expect(!deb.observe(true, false, {100.5, 70.62, 0.5}),
           "respawn/teleport out of ocean clears submersion on frame 1 (zero delay)");
}

// Enclosed underwater cave world for RoomAcousticController density test.
class SubmergedCaveWorld final : public sprbedrock::spr::IBlockWorld {
public:
    bool underwater = false;

    static bool isWall(sprbedrock::spr::BlockPos p) noexcept {
        return std::abs(p.x) >= 10 || std::abs(p.z) >= 10 || p.y <= 50 || p.y >= 64;
    }

    sprbedrock::spr::RayHit raycast(sprbedrock::spr::Vec3 from, sprbedrock::spr::Vec3 to,
                                    const sprbedrock::spr::BlockPos* ignore) const noexcept override {
        sprbedrock::spr::RayHit miss{};
        miss.point = to;
        const auto d = to - from;
        const int steps = 256;
        for (int i = 1; i <= steps; ++i) {
            const double t = static_cast<double>(i) / steps;
            const auto pt = from + d * t;
            const sprbedrock::spr::BlockPos cell{
                static_cast<int>(std::floor(pt.x)),
                static_cast<int>(std::floor(pt.y)),
                static_cast<int>(std::floor(pt.z))};
            if (ignore && cell.x == ignore->x && cell.y == ignore->y && cell.z == ignore->z)
                continue;
            if (isWall(cell)) {
                return {true, pt, {0.0, 1.0, 0.0}, cell};
            }
        }
        return miss;
    }
    float occlusion(sprbedrock::spr::BlockPos b) const noexcept override {
        return isWall(b) ? 1.0f : 0.0f;
    }
    float reflectivity(sprbedrock::spr::BlockPos b) const noexcept override {
        return isWall(b) ? 1.2f : 0.0f;
    }
    bool sturdyFace(sprbedrock::spr::BlockPos b, sprbedrock::spr::Vec3) const noexcept override {
        return isWall(b);
    }
    bool water(sprbedrock::spr::BlockPos b) const noexcept override {
        return underwater && !isWall(b);
    }
};

void testEndToEndBridgePitchAndUnderwater() {
    using namespace sprbedrock;

    // 1) RoomAcousticController in a stone cave: air -> dive underwater -> surface.
    SubmergedCaveWorld cave;
    spr::RoomAcousticController ctrl;
    cave.underwater = false;
    const auto airSnap = ctrl.evaluateNow(cave, {0.5, 55.62, 0.5}, 0.5f);
    expect(airSnap.valid && airSnap.reverbAuthorized && airSnap.environmentWet > 0.25f,
           "dry stone cave produces lush authorized reverb");

    cave.underwater = true;
    const auto wetSnap = ctrl.evaluateNow(cave, {0.5, 55.62, 0.5}, 0.08f);
    expect(wetSnap.valid && !wetSnap.reverbAuthorized && !wetSnap.echoAuthorized &&
               wetSnap.environmentWet == 0.0f &&
               wetSnap.acoustics.echoSendGain == 0.0f &&
               wetSnap.acoustics.sendGain[0] == 0.0f &&
               wetSnap.acoustics.sendGain[3] == 0.0f,
           "flooded/submerged cave suppresses reverb & echo to zero due to water density");

    cave.underwater = false;
    const auto surfacedSnap = ctrl.evaluateNow(cave, {0.5, 55.62, 0.5}, 0.5f);
    expect(surfacedSnap.reverbAuthorized && surfacedSnap.environmentWet > 0.15f,
           "surfacing into cave air pocket immediately restores cave reverb");

    // 2) Live FmodMasterEfxBridge end-to-end test: C4->C3 + underwater dive + menu gate.
    void* lib = dlopen("libfmod.so", RTLD_NOW | RTLD_GLOBAL);
    expect(lib != nullptr, "dlopen fake libfmod.so");
    if (!lib) return;

    auto getSys = reinterpret_cast<void* (*)()>(dlsym(lib, "fakeFmodSystem"));
    auto setRate = reinterpret_cast<void (*)(int)>(dlsym(lib, "fakeFmodSetSampleRate"));
    auto procMaster =
        reinterpret_cast<int (*)(const float*, float*, unsigned int, int)>(
            dlsym(lib, "fakeFmodProcessMaster"));
    auto playUi = reinterpret_cast<void* (*)(const char*)>(dlsym(lib, "fakeFmodPlayUiSound"));
    expect(getSys && setRate && procMaster, "fake FMOD master entry points loaded");

    constexpr int kRate = 24000; // exact Android Bedrock mixer rate
    setRate(kRate);
    void* sys = getSys();
    audio::FmodSourceTap::install();
    audio::FmodMasterEfxBridge::publishRoomShape(4.0f, 0.55f, 0.80f);
    audio::FmodMasterEfxBridge::publishAcoustics(airSnap.acoustics);
    audio::FmodMasterEfxBridge::tick(sys, true, true, 0.72f);
    expect(audio::FmodMasterEfxBridge::attached(), "master EFX bridge attached at 24 kHz");

    constexpr unsigned int kFrames = 256;
    std::vector<float> in(kFrames * 2, 0.0f);
    std::vector<float> out(kFrames * 2, 0.0f);
    auto pumpTone = [&](double hz, int blocks, float amp, bool underwater,
                        std::vector<float>* captureOut = nullptr) {
        static double ph = 0.0;
        for (int b = 0; b < blocks; ++b) {
            if (underwater) {
                audio::FmodMasterEfxBridge::setUnderwaterSubmersion(true, false);
            }
            audio::FmodMasterEfxBridge::publishAcoustics(airSnap.acoustics);
            for (unsigned int f = 0; f < kFrames; ++f) {
                const float s = (amp > 0.0f)
                    ? harmonicSample(ph, hz, kRate, amp)
                    : 0.0f;
                in[f * 2u] = s;
                in[f * 2u + 1u] = s;
            }
            procMaster(in.data(), out.data(), kFrames, 2);
            if (captureOut) {
                for (unsigned int f = 0; f < kFrames; ++f) {
                    captureOut->push_back(0.5f * (out[f * 2u] + out[f * 2u + 1u]));
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    };

    // Feed C4 -> C3 through live bridge and confirm appliedPitchRatio drops to ~0.50
    // and holds across the pure reverb tail!
    pumpTone(kFreqC4, 38, 0.28f, false);
    pumpTone(kFreqC3, 35, 0.28f, false);
    const auto stDrop = audio::FmodMasterEfxBridge::status();
    expect(stDrop.appliedPitchRatio >= 0.49f && stDrop.appliedPitchRatio <= 0.56f,
           "live FmodMasterEfxBridge tracks C4->C3 downward pitch (~0.50)");

    std::vector<float> liveTail;
    pumpTone(0.0, 45, 0.0f, false, &liveTail);
    const double liveC3 = bandRmsAtFreq(liveTail, kRate, 1024, liveTail.size() - 1024, kFreqC3);
    const double liveC4 = bandRmsAtFreq(liveTail, kRate, 1024, liveTail.size() - 1024, kFreqC4);
    expect(liveC3 > liveC4 * 2.0,
           "live FmodMasterEfxBridge continuing cave tail sustains OG C3 over C4");

    // Now splash underwater inside the cave while a loud treble tone plays:
    //   - reverb tail vanishes to zero,
    //   - 3.5 kHz treble gets heavily muffled!
    std::vector<float> subOut;
    pumpTone(3500.0, 45, 0.35f, true, &subOut);
    const auto stSub = audio::FmodMasterEfxBridge::status();
    expect(stSub.underwaterActive && stSub.underwaterSubmersion > 0.95f,
           "live bridge engages full underwater submersion");
    const std::size_t tailOff = subOut.size() / 2;
    double subSq = 0.0;
    for (std::size_t i = tailOff; i < subOut.size(); ++i) {
        subSq += static_cast<double>(subOut[i]) * subOut[i];
    }
    const double subHighRms = std::sqrt(subSq / static_cast<double>(subOut.size() - tailOff));
    expect(subHighRms < 0.012,
           "live bridge deeply muffles 3.5 kHz treble and kills cave reverb underwater");

    // Pause/UI sound while underwater: clicks & menu audio restore immediately to crisp dry!
    if (playUi != nullptr) {
        playUi("random.click");
        for (int b = 0; b < 10; ++b) {
            audio::FmodMasterEfxBridge::setUnderwaterSubmersion(true, false);
            for (unsigned int f = 0; f < kFrames; ++f) {
                in[f * 2u] = 0.30f * std::sin(0.8f * static_cast<float>(f));
                in[f * 2u + 1u] = in[f * 2u];
            }
            procMaster(in.data(), out.data(), kFrames, 2);
        }
        expect(audio::FmodMasterEfxBridge::status().underwaterSubmersion == 0.0f,
               "opening pause/menu while underwater clears muffling so UI stays 100% crisp");
    }

    // Clear underwater & tear down cleanly.
    audio::FmodMasterEfxBridge::clearUnderwater();
    audio::FmodMasterEfxBridge::stop();
    expect(!audio::FmodMasterEfxBridge::status().underwaterActive &&
               audio::FmodMasterEfxBridge::status().underwaterSubmersion == 0.0f &&
               audio::FmodMasterEfxBridge::status().appliedPitchRatio == 1.0f,
           "bridge stop resets underwater & pitch states cleanly");
    audio::FmodSourceTap::uninstall();
}

#endif // !SPZR_NEWER_SUPPORT

} // namespace

int main() {
#if defined(SPZR_NEWER_SUPPORT)
    // Verify Newer Support (1.26.60+) remains completely untouched by OG-only changes.
    expect(spzr::version::Version == "0.1.9.6-mc26.60+",
           "Newer Support version strictly unchanged at 0.1.9.6-mc26.60+");
    sprbedrock::bedrock::BedrockBlockWorld w;
    expect(!w.water({0, 62, 0}), "Newer Support water() remains unchanged");
    std::printf("pitch_follow_and_water_test (Newer Support isolation): %d/%d passed\n",
                g_checks - g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
#else
    expect(spzr::version::Version == "0.1.9.7-spp-stage1",
           "OG version updated to 0.1.9.7-spp-stage1");
    testSteppedAndGlidingC4ToC3(48000);
    testSteppedAndGlidingC4ToC3(24000);
    testSteadyPitchAndNoiseImmunity();
    testUnderwaterDrowningDsp();
    testWaterSubmersionSafetyAndWorldScenarios();
    testEndToEndBridgePitchAndUnderwater();
    std::printf("pitch_follow_and_water_test (OG 1.26.52): %d/%d checks passed\n",
                g_checks - g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
#endif
}
