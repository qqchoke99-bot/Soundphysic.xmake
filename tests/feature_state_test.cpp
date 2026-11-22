#include "bedrock/FeatureState.hpp"

#include <cstdio>

int main() {
    using sprbedrock::bedrock::FeatureState;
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
    check(value.soundOcclusion && value.occlusionLowpass && value.occlusionVolume,
          "occlusion sub-controls and occlusion volume start enabled");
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
    std::printf("SPZR feature state: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
