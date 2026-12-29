#include "bedrock/FeatureState.hpp"

#include <cstdio>

int main() {
    using sprbedrock::bedrock::FeatureState;
    using sprbedrock::bedrock::ReverbType;
    using sprbedrock::bedrock::RtAudioMode;
    auto& state = FeatureState::instance();
    int checks = 0, failures = 0;
    auto check = [&](bool pass, const char* name) {
        ++checks;
        if (!pass) { ++failures; std::fprintf(stderr, "FAIL: %s\n", name); }
    };

    auto value = state.get();
    check(value.reverb && value.echo && value.occlusion && value.doppler,
          "all five EFX modules match the UI defaults");
    check(!value.rtAudio, "RT Audio (Beta) defaults to off");
    check(!value.hrtf, "HRTF (Beta) defaults to off");
    check(value.reverbType == ReverbType::Legacy,
          "Reverb type defaults to Legacy Reverb");
    state.setReverbType(ReverbType::Modern);
    check(state.get().reverbType == ReverbType::Modern,
          "Reverb type switches to Modern Reverb");
    check(state.get().rtAudio == value.rtAudio &&
              state.get().rayPreset == sprbedrock::spr::RayPreset::Default,
          "Reverb type changes leave other state untouched");
    state.setReverbType(static_cast<ReverbType>(9));
    check(state.get().reverbType == ReverbType::Legacy,
          "Invalid reverb type falls back to Legacy Reverb");
    state.setReverbType(ReverbType::Legacy);
    check(value.rtAudioMode == RtAudioMode::Hybrid,
          "RT Audio mode defaults to Hybrid");
    state.setRtAudioMode(RtAudioMode::Spp);
    check(state.get().rtAudioMode == RtAudioMode::Spp,
          "RT Audio mode switches to SPP");
    state.setRtAudioMode(RtAudioMode::Spr);
    check(state.get().rtAudioMode == RtAudioMode::Spr,
          "RT Audio mode switches to SPR");
    check(state.get().reverbType == ReverbType::Legacy,
          "RT Audio mode changes leave reverb type untouched");
    state.setRtAudioMode(static_cast<RtAudioMode>(7));
    check(state.get().rtAudioMode == RtAudioMode::Hybrid,
          "Invalid RT Audio mode falls back to Hybrid");
    state.setRtAudioMode(RtAudioMode::Hybrid);
    check(!value.soundVisualization, "Sound visualization defaults to off");
    state.setSoundVisualization(true);
    check(state.get().soundVisualization, "Sound visualization switches on");
    check(state.get().reverbType == ReverbType::Legacy,
          "Sound visualization changes leave reverb type untouched");
    state.setSoundVisualization(false);
    check(!state.get().soundVisualization, "Sound visualization switches off");
    check(value.rayPreset == sprbedrock::spr::RayPreset::Default, "Ray Master defaults to Default");
    state.setCustomRayCounts({60, 50, 16, 11});
    state.setRayPreset(sprbedrock::spr::RayPreset::Custom);
    check(state.get().effectiveRayCounts().basic == 60 && state.get().effectiveRayCounts().directional == 50 && state.get().effectiveRayCounts().primary == 16 && state.applyTo({}).maxOcclusionRays == 11, "Custom uses the chosen counts");
    state.setRayPreset(sprbedrock::spr::RayPreset::High);
    check(state.get().effectiveRayCounts().basic == 68 && state.get().effectiveRayCounts().directional == 68 && state.get().effectiveRayCounts().primary == 32 && state.applyTo({}).maxOcclusionRays == 32 && state.get().reverb, "High uses fixed maximum counts");
    state.setRayPreset(sprbedrock::spr::RayPreset::Default);
    check(state.get().effectiveRayCounts().basic == 32 && state.get().effectiveRayCounts().directional == 68 && state.get().effectiveRayCounts().primary == 24 && state.applyTo({}).maxOcclusionRays == 20 && state.get().reverb, "Default restores the original counts");
    check(value.soundOcclusion && value.occlusionLowpass && value.occlusionVolume,
          "occlusion sub-controls and occlusion volume start enabled");
    state.setRayPreset(sprbedrock::spr::RayPreset::Custom);
    state.setCustomRayCounts({80, 120, 16, 0});
    check(state.applyTo({}).maxOcclusionRays == 1, "custom occlusion clamps to minimum");
    state.setCustomRayCounts({80, 120, 16, 99});
    check(state.applyTo({}).maxOcclusionRays == 32, "custom occlusion clamps to maximum");
    state.setRayPreset(sprbedrock::spr::RayPreset::Default);
    auto modes = value.occlusionModes();
    check(modes.soundOcclusionEnabled() && modes.lowpassEnabled() &&
          modes.volumeEnabled() && modes.anyEnabled(),
          "default occlusion modes enable all three occlusion stages");
    auto applied = state.applyTo(sprbedrock::spr::SoundPhysicsConfig{});
    check(applied.occlusionVolume == 0.35f,
          "enabled Occlusion Volume applies a fixed remaining loudness");

    state.setOcclusionVolume(false);
    value = state.get();
    modes = value.occlusionModes();
    applied = state.applyTo(sprbedrock::spr::SoundPhysicsConfig{});
    check(!value.occlusionVolume && !modes.volumeEnabled() &&
          modes.soundOcclusionEnabled() && modes.lowpassEnabled() &&
          applied.occlusionVolume == 1.0f,
          "disabling Occlusion Volume restores direct volume while preserving obstruction and lowpass");

    state.setOcclusionVolume(true);
    state.setSoundOcclusion(false);
    state.setOcclusionLowpass(false);
    value = state.get();
    modes = value.occlusionModes();
    applied = state.applyTo(sprbedrock::spr::SoundPhysicsConfig{});
    check(value.occlusionVolume && modes.volumeEnabled() && modes.anyEnabled() &&
          !modes.soundOcclusionEnabled() && !modes.lowpassEnabled() &&
          !applied.soundOcclusion && !applied.occlusionLowpass &&
          applied.occlusionVolume == 0.35f,
          "Occlusion Volume remains active even when Sound Occlusion and Lowpass are off");

    state.setOcclusion(false);
    modes = state.get().occlusionModes();
    check(modes.volumeEnabled() && modes.anyEnabled() &&
          !modes.soundOcclusionEnabled() && !modes.lowpassEnabled(),
          "Occlusion Volume remains an independent module when Occlusion card is off");

    state.setOcclusionVolume(false);
    modes = state.get().occlusionModes();
    check(!modes.anyEnabled(),
          "disabling both Occlusion and Occlusion Volume turns off all occlusion stages");

    state.setOcclusion(true);
    state.setSoundOcclusion(false);
    state.setOcclusionLowpass(true);
    modes = state.get().occlusionModes();
    check(!modes.soundOcclusionEnabled() && modes.lowpassEnabled() &&
          !modes.volumeEnabled() && modes.anyEnabled(),
          "Occlusion Lowpass works independently as a standalone mode");

    state.setSoundOcclusion(true);
    state.setOcclusionLowpass(false);
    modes = state.get().occlusionModes();
    check(modes.soundOcclusionEnabled() && !modes.lowpassEnabled() &&
          !modes.volumeEnabled() && modes.anyEnabled(),
          "Sound Occlusion works independently as a standalone mode");

    state.setDoppler(false);
    check(!state.get().doppler, "Doppler Effect toggles off cleanly");
    state.setDoppler(true);
    check(state.get().doppler, "Doppler Effect toggles on cleanly");

    // RT Audio is the one toggle that changes how the mix sounds, so it must ship off:
    // SPZR has to behave exactly like today until the user opts in.
    check(!value.rtAudio, "RT Audio (Beta) is disabled by default");
    state.setRtAudio(true);
    check(state.get().rtAudio, "RT Audio (Beta) toggles on cleanly");
    state.setRtAudio(false);
    check(!state.get().rtAudio, "RT Audio (Beta) toggles off cleanly");
    state.setHrtf(true);
    check(state.get().hrtf, "HRTF (Beta) toggles on cleanly");
    state.setHrtf(false);
    check(!state.get().hrtf, "HRTF (Beta) toggles off cleanly");

    // Enabling it must not disturb any other module.
    const auto before = state.get();
    state.setRtAudio(true);
    const auto after = state.get();
    check(before.reverb == after.reverb && before.echo == after.echo &&
          before.occlusion == after.occlusion && before.doppler == after.doppler &&
          before.soundOcclusion == after.soundOcclusion &&
          before.occlusionVolume == after.occlusionVolume &&
          before.occlusionLowpass == after.occlusionLowpass &&
          before.hrtf == after.hrtf,
          "RT Audio leaves every other feature toggle untouched");
    state.setRtAudio(false);

    state.setOcclusion(true);
    state.setOcclusionVolume(true);
    state.setSoundOcclusion(true);
    state.setOcclusionLowpass(true);

    // RT Audio acoustic mode: Legacy by default, so the shipped acoustics are what an
    // existing user keeps without touching anything.
    check(state.get().acousticMode == sprbedrock::spr::AcousticMode::Legacy,
          "acoustic mode defaults to Legacy");
    {
        auto config = state.applyTo(sprbedrock::spr::SoundPhysicsConfig{});
        check(config.acousticMode == sprbedrock::spr::AcousticMode::Legacy,
              "Legacy reaches the evaluated config unchanged");
    }
    state.setAcousticMode(sprbedrock::bedrock::AcousticMode::Realistic);
    check(state.get().acousticMode == sprbedrock::spr::AcousticMode::Realistic,
          "Realistic is stored");
    {
        auto config = state.applyTo(sprbedrock::spr::SoundPhysicsConfig{});
        check(config.acousticMode == sprbedrock::spr::AcousticMode::Realistic,
              "Realistic reaches the evaluated config");
    }
    // The mode must not disturb the other modules.
    {
        const auto snap = state.get();
        check(snap.rtAudioMode == sprbedrock::bedrock::RtAudioMode::Hybrid &&
              snap.reverbType == sprbedrock::bedrock::ReverbType::Legacy &&
              snap.occlusion && snap.reverb && snap.echo,
              "acoustic mode leaves the reverb type and feature toggles untouched");
    }
    // A garbage value can never silently turn the physics on.
    state.setAcousticMode(static_cast<sprbedrock::bedrock::AcousticMode>(99));
    check(state.get().acousticMode == sprbedrock::spr::AcousticMode::Legacy,
          "an out-of-range acoustic mode falls back to Legacy");
    {
        auto config = sprbedrock::spr::validated(sprbedrock::spr::SoundPhysicsConfig{});
        config.acousticMode = static_cast<sprbedrock::spr::AcousticMode>(7);
        check(sprbedrock::spr::validated(config).acousticMode ==
                  sprbedrock::spr::AcousticMode::Legacy,
              "config validation also forces Legacy for an unknown mode");
    }
    state.setAcousticMode(sprbedrock::bedrock::AcousticMode::Legacy);

    std::printf("SPZR feature state: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
