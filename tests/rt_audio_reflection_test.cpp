// Does RT Audio (Beta) actually do anything, and is "off" genuinely inert?
//
// The toggle is only honest if both halves hold:
//
//   OFF - the reflection cluster must be exactly the loopback voicing constants, so the
//         mix is bit-identical to before the feature existed. A toggle that quietly
//         changes the sound when disabled would make every A/B comparison a lie.
//   ON  - REFLECTIONS_DELAY must move with the measured early-arrival distance, and
//         REFLECTIONS_GAIN must follow early visibility. Without the delay moving, the
//         feature is inaudible no matter how the gain is set, because OpenAL Soft's four
//         early taps are fixed at 0, 1.0, 2.1 and 3.4 ms and only ReflectionsDelay
//         shifts them.
//
// Measured through the real vendored OpenAL Soft EAX reverb on the loopback device, the
// same harness reverb_pitch_tracking_test.cpp uses.
#include "audio/OpenAlSoftEfx.hpp"

#include <AL/alext.h>
#include <cmath>
#include <cstdio>

namespace {

int failures = 0;
void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "[rt-audio] FAIL: %s\n", what);
        ++failures;
    }
}

constexpr int kRate = 24000;

// Read one EAX reverb parameter back off band 0's effect object. Returns NaN on failure.
float readParam(sprbedrock::audio::OpenAlSoftEfx& fx, int param) {
    const ALuint band = fx.reverbs()[0];
    if (band == 0) return std::nanf("");
    float value = std::nanf("");
    alGetEffectf(band, param, &value);
    return value;
}

} // namespace

int main() {
    sprbedrock::audio::OpenAlSoftEfx fx;
    if (!fx.initializeLoopback(kRate)) {
        std::fprintf(stderr, "[rt-audio] FAIL: loopback init\n");
        return 1;
    }
    ALCcontext* prev = fx.makeCurrent();
    fx.configureLoopbackVoicing(sprbedrock::spr::SoundPhysicsConfig{});

    // --- Baseline: what the loopback constants are with RT Audio never enabled. ------
    const float baseGain = readParam(fx, AL_EAXREVERB_REFLECTIONS_GAIN);
    const float baseDelay = readParam(fx, AL_EAXREVERB_REFLECTIONS_DELAY);
    std::printf("[rt-audio] baseline reflections gain=%.3f delay=%.4fs\n",
                static_cast<double>(baseGain), static_cast<double>(baseDelay));

    expect(std::isfinite(baseGain) && baseGain > 0.5f,
           "loopback voicing must set a real reflections gain to begin with");
    expect(std::isfinite(baseDelay) && baseDelay < 0.01f,
           "loopback voicing leaves the early cluster at ~0 ms (the thing RT Audio changes)");

    // --- Disabled call must not change a thing. -------------------------------------
    fx.applyReflectionShape(false, 0.9f, 40.0f);
    const float offGain = readParam(fx, AL_EAXREVERB_REFLECTIONS_GAIN);
    const float offDelay = readParam(fx, AL_EAXREVERB_REFLECTIONS_DELAY);
    expect(std::abs(offGain - baseGain) < 1.0e-6f,
           "disabled RT Audio leaves reflections gain bit-identical");
    expect(std::abs(offDelay - baseDelay) < 1.0e-6f,
           "disabled RT Audio leaves reflections delay bit-identical");
    std::printf("[rt-audio] disabled: gain=%.3f delay=%.4fs (unchanged)\n",
                static_cast<double>(offGain), static_cast<double>(offDelay));

    // --- Enabled with a real early path: delay must move to the flight time. --------
    const float metres = 34.3f;                     // 100 ms of flight at 343 m/s
    fx.applyReflectionShape(true, 0.80f, metres);
    const float onGain = readParam(fx, AL_EAXREVERB_REFLECTIONS_GAIN);
    const float onDelay = readParam(fx, AL_EAXREVERB_REFLECTIONS_DELAY);
    std::printf("[rt-audio] enabled:  gain=%.3f delay=%.4fs (expected ~%.4fs)\n",
                static_cast<double>(onGain), static_cast<double>(onDelay),
                static_cast<double>(metres / 343.0f));

    expect(onDelay > 0.05f,
           "enabled RT Audio moves the early cluster out to the measured flight time - "
           "without this the feature is inaudible");
    expect(std::abs(onDelay - metres / 343.0f) < 0.02f,
           "reflections delay tracks the measured early-arrival distance");
    expect(onGain > 0.05f && onGain < baseGain,
           "reflections gain is scaled by visibility and stays below the loopback "
           "constant so early energy cannot comb against the dry signal");

    // --- Visibility must actually gate it. ------------------------------------------
    fx.applyReflectionShape(true, 0.0f, metres);
    const float darkGain = readParam(fx, AL_EAXREVERB_REFLECTIONS_GAIN);
    expect(darkGain < 0.02f,
           "zero early visibility collapses the reflected cluster instead of leaving a "
           "stale bright one from the previous room");

    // --- Turning it back off must restore the baseline exactly. ---------------------
    fx.applyReflectionShape(false, 0.0f, 0.0f);
    const float restoredGain = readParam(fx, AL_EAXREVERB_REFLECTIONS_GAIN);
    const float restoredDelay = readParam(fx, AL_EAXREVERB_REFLECTIONS_DELAY);
    expect(std::abs(restoredGain - baseGain) < 1.0e-6f,
           "disabling RT Audio restores the exact loopback reflections gain");
    expect(std::abs(restoredDelay - baseDelay) < 1.0e-6f,
           "disabling RT Audio restores the exact loopback reflections delay");
    std::printf("[rt-audio] restored: gain=%.3f delay=%.4fs\n",
                static_cast<double>(restoredGain), static_cast<double>(restoredDelay));

    fx.restoreCurrent(prev);
    fx.shutdown();

    if (failures == 0) {
        std::puts("[rt-audio] RT Audio (Beta) moves the early-reflection cluster to the "
                  "measured flight time when on, and is bit-identical when off.");
    }
    return failures == 0 ? 0 : 1;
}
