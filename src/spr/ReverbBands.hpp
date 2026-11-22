// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "spr/SoundPhysicsConfig.hpp"

#include <array>

namespace sprbedrock::spr {

// Per-band decay as a multiple of the measured room T60, in the same order as the
// bands below: early, mid, main, cavern. OpenAlSoftEfx::applyReverbShape scales the
// committed EAX decay time by these.
//
// T60 is by definition the -60 dB point, so the SLOWEST band - not the room T60 -
// defines when a tail is actually inaudible. Anything scheduling a release (the
// permission hold in FmodMasterEfxBridge) must wait for this multiple or it will cut a
// band that still has audible energy left. Keep the two in sync through this constant
// rather than by copying 1.35 into a timer.
inline constexpr float kBandDecayMult[4] = {0.25f, 0.60f, 1.00f, 1.35f};
inline constexpr float kLongestBandDecayMult = 1.35f;

// Direct translation of upstream config/ReverbParams.java into the four
// OpenAL EAX-reverb effect presets. Values stay in OpenAL Soft's EFX units.
struct ReverbBand {
    float decayTime = 0.15f;
    float density = 0.0f;
    float diffusion = 1.0f;
    float gain = 0.0f;
    float gainHF = 0.99f;
    float decayHFRatio = 0.7f;
    float reflectionsGain = 0.0f;
    float reflectionsDelay = 0.01f;
    float lateReverbGain = 1.26f;
    float lateReverbDelay = 0.011f;
    float airAbsorptionGainHF = 0.994f;
    float roomRolloffFactor = 0.15f;
};

inline std::array<ReverbBand, 4> makeReverbBands(const SoundPhysicsConfig& raw) noexcept {
    const auto c = validated(raw);
    const float base = 0.7f * c.reverbGain * 0.85f;
    const float brightness = c.reverbBrightness;
    const float attenuation = c.attenuationFactor;
    return {{
        {0.15f, 0.0f, 1.0f, 0.2f * base, 0.99f, 0.6f * brightness,
         2.5f, 0.001f, 1.26f, 0.011f, 0.994f, 0.16f * attenuation},
        {0.55f, 0.0f, 1.0f, 0.3f * base, 0.99f, 0.7f * brightness,
         0.2f, 0.015f, 1.26f, 0.011f, 0.994f, 0.15f * attenuation},
        {1.68f, 0.1f, 1.0f, 0.5f * base, 0.99f, 0.7f * brightness,
         0.0f, 0.021f, 1.26f, 0.021f, 0.994f, 0.13f * attenuation},
        {4.142f, 0.5f, 1.0f, 0.4f * base, 0.89f, 0.7f * brightness,
         0.0f, 0.025f, 1.26f, 0.021f, 0.994f, 0.11f * attenuation},
    }};
}

} // namespace sprbedrock::spr
