// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <cstdint>

namespace sprbedrock::spr {

// RT Audio (Beta) acoustic mode. This is the per-sound physics model, not the reverb
// type and not the SPP/SPR authority choice:
//   Legacy    - the shipped acoustics. Every physics upgrade below is OFF, so the
//               result is bit-identical to the build before this setting existed.
//   Realistic - physically based upgrades applied to the same ray data:
//               * reflection arrival uses real distance / 343 m/s instead of a
//                 distance*0.12*reflectivity proxy,
//               * distance falloff follows inverse-square, not a linear ramp,
//               * air absorption is frequency dependent (HF dies with distance),
//               * wall occlusion is frequency dependent (highs blocked harder),
//               * diffuse materials scatter the bounce instead of mirroring it,
//               * room reverb gains a pre-delay from the nearest reflection distance.
// The default is Legacy on purpose: nothing changes for existing users.
enum class AcousticMode : unsigned {
    Legacy = 0,
    Realistic = 1,
};

// Native value model translated from upstream SoundPhysicsConfig.java.
// Launcher/config parsing fills this on the game thread; audio-side readers
// receive a validated immutable snapshot.
struct SoundPhysicsConfig {
    bool enabled = true;

    float attenuationFactor = 1.0f;
    float reverbAttenuationDistance = 0.0f;
    float reverbGain = 1.0f;
    float reverbBrightness = 1.0f;
    float reverbDistance = 1.5f;
    float blockAbsorption = 1.0f;
    // Additional direct-level scale for obstructed sound, applied in proportion to
    // material blocking; 1 leaves the material transmission model unchanged, 0 adds
    // maximum attenuation. Clear paths are unaffected.
    float occlusionVolume = 1.0f;
    bool soundOcclusion = true;
    bool occlusionLowpass = true;
    float occlusionVariation = 0.35f;
    float defaultBlockReflectivity = 0.5f;
    float defaultBlockOcclusionFactor = 1.0f;
    float soundDistanceAllowance = 4.0f;
    float airAbsorption = 1.0f;
    // RT Audio (Beta) acoustic mode; see AcousticMode above.
    AcousticMode acousticMode = AcousticMode::Legacy;
    float underwaterFilter = 0.9f;
    bool evaluateAmbientSounds = false;

    std::uint32_t environmentEvaluationRayCount = 32;
    std::uint32_t environmentEvaluationRayBounces = 4;
    float nonFullBlockOcclusionFactor = 0.25f;
    std::uint32_t maxOcclusionRays = 20;
    float maxOcclusion = 64.0f;
    bool strictOcclusion = false;
    // Experimental, internal opt-in only. Not exposed in the launcher or enabled
    // by RT Audio; requires validation before using it in a shipping preset.
    bool experimentalPermeation = false;
    bool soundDirectionEvaluation = true;
    // RT Audio can weight apparent reflection direction by each bounce's surface.
    bool materialWeightedDirections = false;
    bool redirectNonOccludedSounds = true;
    bool updateMovingSounds = false;
    std::uint32_t soundUpdateIntervalTicks = 5;
    double maxSoundProcessingDistance = 512.0;

    bool unsafeLevelAccess = false; // remains false in Bedrock port: game-thread snapshot only
    std::uint32_t levelCloneRangeChunks = 4;
    std::uint32_t levelCloneMaxRetainTicks = 20;
    std::uint32_t levelCloneMaxRetainBlockDistance = 16;

    bool debugLogging = false;
    bool occlusionLogging = false;
    bool environmentLogging = false;
    bool performanceLogging = false;
    bool renderSoundBounces = false;
    bool renderOcclusion = false;

    bool simpleVoiceChatIntegration = true; // mapped to Bedrock voice categories if present
    bool hearSelf = false;
};

inline SoundPhysicsConfig validated(SoundPhysicsConfig c) noexcept {
    c.attenuationFactor = std::clamp(c.attenuationFactor, 0.1f, 1.0f);
    c.reverbAttenuationDistance = std::clamp(c.reverbAttenuationDistance, 0.0f, 512.0f);
    c.reverbGain = std::clamp(c.reverbGain, 0.1f, 2.0f);
    c.reverbBrightness = std::clamp(c.reverbBrightness, 0.1f, 2.0f);
    c.reverbDistance = std::clamp(c.reverbDistance, 0.1f, 16.0f);
    c.blockAbsorption = std::clamp(c.blockAbsorption, 0.1f, 4.0f);
    c.occlusionVolume = std::clamp(c.occlusionVolume, 0.0f, 1.0f);
    c.occlusionVariation = std::clamp(c.occlusionVariation, 0.0f, 16.0f);
    c.defaultBlockReflectivity = std::clamp(c.defaultBlockReflectivity, 0.1f, 4.0f);
    c.defaultBlockOcclusionFactor = std::clamp(c.defaultBlockOcclusionFactor, 0.0f, 10.0f);
    c.soundDistanceAllowance = std::clamp(c.soundDistanceAllowance, 1.0f, 6.0f);
    c.airAbsorption = std::clamp(c.airAbsorption, 0.0f, 5.0f);
    // Realistic is the only value above Legacy; anything out of range falls back to
    // Legacy so an unknown persisted number can never change the shipped acoustics.
    if (c.acousticMode != AcousticMode::Realistic) c.acousticMode = AcousticMode::Legacy;
    c.underwaterFilter = std::clamp(c.underwaterFilter, 0.0f, 1.0f);
    c.environmentEvaluationRayCount = std::clamp(c.environmentEvaluationRayCount, 8u, 64u);
    c.environmentEvaluationRayBounces = std::clamp(c.environmentEvaluationRayBounces, 2u, 64u);
    c.nonFullBlockOcclusionFactor = std::clamp(c.nonFullBlockOcclusionFactor, 0.0f, 1.0f);
    c.maxOcclusionRays = std::clamp(c.maxOcclusionRays, 1u, 128u);
    c.maxOcclusion = std::clamp(c.maxOcclusion, 0.0f, 1024.0f);
    c.soundUpdateIntervalTicks = std::max(c.soundUpdateIntervalTicks, 1u);
    c.maxSoundProcessingDistance = std::max(c.maxSoundProcessingDistance, 0.0);
    c.levelCloneRangeChunks = std::clamp(c.levelCloneRangeChunks, 2u, 16u);
    c.levelCloneMaxRetainTicks = std::max(c.levelCloneMaxRetainTicks, 1u);
    c.levelCloneMaxRetainBlockDistance = std::max(c.levelCloneMaxRetainBlockDistance, 1u);
    // Unsafe live-world reads are intentionally not supported in the Bedrock port.
    c.unsafeLevelAccess = false;
    return c;
}

} // namespace sprbedrock::spr
