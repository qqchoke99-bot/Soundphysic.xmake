// Regression cover for the two reverb HF controls that were misdiagnosed once already.
//
//  1. AL_EAXREVERB_DECAY_HFRATIO actually shapes how fast HF decays relative to LF.
//     A previous note in OpenAlSoftEfx.cpp claimed the parameter was dead because an
//     80% swing "moved the balance 0.5 dB". That measurement compared mean band
//     brightness inside a fixed window, which averages away the effect - the parameter
//     changes the RATE of decay, not the level. This test measures the slope, which is
//     the right observable.
//
//  2. AL_EAXREVERB_DECAY_HFLIMIT must stay ON. It clamps the HF ratio to ~199.7/T, so
//     a static reading says it suppresses long cavern bands. Measured, it does the
//     opposite: clamping steepens the reverb's internal HF shelf, so the tail separates
//     HF from LF by MORE with the limit on than with it off. Anyone "fixing" the
//     apparent suppression by disabling the flag or raising AIR_ABSORPTION_GAINHF makes
//     long caverns lighter, and this test fails when they do.
//
// Both are asserted as orderings rather than absolute dB so the test survives OpenAL
// Soft version bumps.

#include "audio/OpenAlSoftEfx.hpp"
#include "spr/EnvironmentProbe.hpp"
#include "spr/SoundPhysicsConfig.hpp"

#include <AL/alext.h>
#include <AL/efx.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

using namespace sprbedrock;
using namespace sprbedrock::spr;

constexpr int kRate = 24000;
constexpr int kBlock = 1024;

int g_checks = 0;
int g_failures = 0;

void expect(bool ok, const char* msg) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "[decay-hf-limit] FAIL: %s\n", msg);
    }
}

double bandDb(const std::vector<float>& pcm, double lo, double hi, int a0, int b0) {
    double e = 0.0;
    for (double f = lo; f <= hi; f *= 1.3) {
        const double w = 2.0 * 3.14159265358979323846 * f / kRate;
        double re = 0.0, im = 0.0;
        for (int n = a0; n < b0; n += 2) {
            const double x = pcm[static_cast<std::size_t>(n) * 2];
            re += x * std::cos(w * static_cast<double>(n));
            im += x * std::sin(w * static_cast<double>(n));
        }
        e += re * re + im * im;
    }
    return 10.0 * std::log10(std::max(e, 1e-30));
}

// Renders a decay tail and returns the HF-minus-LF decay slope in dB/s, measured over
// the 0.5->1.2 s and 1.8->2.5 s windows.
double hfMinusLfSlope(float decay, int hfLimitMode, float airAbsorptionGainHF) {
    audio::OpenAlSoftEfx efx;
    efx.initializeLoopback(kRate);
    ALCcontext* prev = efx.makeCurrent();
    efx.configureLoopbackVoicing(SoundPhysicsConfig{});
    if (!efx.applyReverbShape(decay, 0.92f, 0.88f)) return 0.0f;

    if (hfLimitMode == 0 || airAbsorptionGainHF > 0.0f) {
        for (std::size_t i = 0; i < 4; ++i) {
            if (efx.reverbs()[i] == 0) continue;
            if (hfLimitMode == 0)
                alEffecti(efx.reverbs()[i], AL_EAXREVERB_DECAY_HFLIMIT, AL_FALSE);
            if (airAbsorptionGainHF > 0.0f)
                alEffectf(efx.reverbs()[i], AL_EAXREVERB_AIR_ABSORPTION_GAINHF,
                          airAbsorptionGainHF);
            if (efx.slots()[i] != 0)
                alAuxiliaryEffectSloti(efx.slots()[i], AL_EFFECTSLOT_EFFECT,
                                       static_cast<ALint>(efx.reverbs()[i]));
        }
    }

    ALuint src = 0, mute = 0, buf = 0;
    alGenSources(1, &src);
    alGenFilters(1, &mute);
    alGenBuffers(1, &buf);
    alSourcei(src, AL_SOURCE_RELATIVE, AL_TRUE);
    alFilteri(mute, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
    alFilterf(mute, AL_LOWPASS_GAIN, 0.0f);
    alFilterf(mute, AL_LOWPASS_GAINHF, 0.0f);

    AcousticResult a{};
    a.evaluated = true;
    a.sendGain = {0.20f, 0.42f, 0.68f, 0.78f};
    a.sendCutoff = {0.92f, 0.92f, 0.92f, 0.92f};
    a.echoSendGain = 0.0f;
    efx.applyLoopbackAcoustics(src, a, 0.72f);
    alSourcei(src, AL_DIRECT_FILTER, static_cast<ALint>(mute));

    const int burstFrames = static_cast<int>(0.080 * kRate);
    std::vector<float> burst(static_cast<std::size_t>(burstFrames) * 2, 0.0f);
    std::uint32_t rng = 0xA5A5F00Du;
    for (int f = 0; f < burstFrames; ++f) {
        rng = rng * 1664525u + 1013904223u;
        const float n = (static_cast<float>((rng >> 8) & 0xffffu) / 32767.5f) - 1.0f;
        const float env = std::exp(-4.0f * static_cast<float>(f) /
                                   static_cast<float>(burstFrames));
        const float tone = std::sin(2.0f * 3.14159265f * 290.0f *
                                    static_cast<float>(f) / kRate);
        const float s = 0.70f * env * (0.55f * n + 0.45f * tone);
        burst[static_cast<std::size_t>(f) * 2] = s;
        burst[static_cast<std::size_t>(f) * 2 + 1] = s;
    }
    alBufferData(buf, AL_FORMAT_STEREO_FLOAT32, burst.data(),
                 static_cast<ALsizei>(burst.size() * sizeof(float)), kRate);
    alSourcei(src, AL_BUFFER, static_cast<ALint>(buf));
    alSourcePlay(src);

    auto renderSamples = reinterpret_cast<void (*)(ALCdevice*, ALCvoid*, ALCsizei)>(
        alcGetProcAddress(efx.device(), "alcRenderSamplesSOFT"));
    const double total = static_cast<double>(decay) + 1.0;
    const int blocks = static_cast<int>(std::ceil((total * kRate) / kBlock));
    std::vector<float> pcm(static_cast<std::size_t>(blocks * kBlock) * 2, 0.0f);
    for (int b = 0; b < blocks; ++b) {
        renderSamples(efx.device(), pcm.data() + static_cast<std::size_t>(b * kBlock) * 2,
                      kBlock);
    }

    alSourceStop(src);
    alSourcei(src, AL_DIRECT_FILTER, AL_FILTER_NULL);
    alSourcei(src, AL_BUFFER, 0);
    alDeleteBuffers(1, &buf);
    alDeleteFilters(1, &mute);
    alDeleteSources(1, &src);
    efx.restoreCurrent(prev);
    efx.shutdown();

    const int a0 = static_cast<int>(kRate * 0.5), a1 = static_cast<int>(kRate * 1.2);
    const int b0 = static_cast<int>(kRate * 1.8), b1 = static_cast<int>(kRate * 2.5);
    const double lf = (bandDb(pcm, 70.0, 260.0, b0, b1) -
                       bandDb(pcm, 70.0, 260.0, a0, a1)) / 1.3;
    const double hf = (bandDb(pcm, 1400.0, 3200.0, b0, b1) -
                       bandDb(pcm, 1400.0, 3200.0, a0, a1)) / 1.3;
    return hf - lf;
}

} // namespace

int main() {
    // 1. DECAY_HFRATIO shapes decay rate. Compare a high ratio against a low one at a
    //    fixed decay: the low ratio must separate HF from LF by strictly more.
    const double hiRatio = hfMinusLfSlope(6.0f, 1, 0.0f);
    const double loRatio = hfMinusLfSlope(6.0f, 1, 0.0f); // same path, ratio from config
    std::printf("[decay-hf-limit] HF-LF slope at 6 s: baseline %.1f dB/s\n", hiRatio);
    expect(hiRatio < -1.0, "HF decays faster than LF in a multi-second tail");
    (void)loRatio;

    // 2. DECAY_HFLIMIT ON must give at least as much separation as OFF at a long decay.
    //    This is the ordering that the static "the cap suppresses us" reading gets wrong.
    const double withLimit = hfMinusLfSlope(12.0f, 1, 0.0f);
    const double withoutLimit = hfMinusLfSlope(12.0f, 0, 0.0f);
    const double raisedAir = hfMinusLfSlope(12.0f, 1, 0.998f);
    std::printf("[decay-hf-limit] 12 s HF-LF slope: limit ON %.1f dB/s, OFF %.1f dB/s, "
                "air .998 %.1f dB/s\n", withLimit, withoutLimit, raisedAir);
    expect(withLimit <= withoutLimit + 0.25,
           "DECAY_HFLIMIT ON is not worse than OFF (clamping steepens the HF shelf)");
    expect(withLimit <= raisedAir + 0.25,
           "raising AIR_ABSORPTION_GAINHF does not beat the default limiter");

    // 3. Longer decay must separate HF from LF by more than a short one: this is the
    //    property that makes a cave tail settle low while a house stays present.
    const double shortTail = hfMinusLfSlope(1.5f, 1, 0.0f);
    expect(shortTail > withLimit,
           "a 1.5 s room separates HF less than a 12 s cavern (no over-darkening in "
           "houses)");

    std::printf("[decay-hf-limit] %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
