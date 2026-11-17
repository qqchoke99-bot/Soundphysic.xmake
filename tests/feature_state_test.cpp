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
    check(value.reverb && value.echo && value.occlusion && !value.doppler,
          "module defaults match the UI");
    check(value.soundOcclusion && value.occlusionLowpass && value.occlusionVolume,
          "occlusion volume is its own enabled EFX module");
    auto applied = state.applyTo(sprbedrock::spr::SoundPhysicsConfig{});
    check(applied.occlusionVolume == 0.35f,
          "enabled Occlusion Volume applies a fixed remaining loudness");

    state.setOcclusionVolume(false);
    value = state.get();
    applied = state.applyTo(sprbedrock::spr::SoundPhysicsConfig{});
    check(!value.occlusionVolume && applied.occlusionVolume == 1.0f,
          "disabling the module restores normal direct volume");

    state.setOcclusionVolume(true);
    state.setSoundOcclusion(false);
    state.setOcclusionLowpass(false);
    value = state.get();
    applied = state.applyTo(sprbedrock::spr::SoundPhysicsConfig{});
    check(value.occlusionVolume && !applied.soundOcclusion &&
          !applied.occlusionLowpass && applied.occlusionVolume == 0.35f,
          "volume EFX, obstruction tracing, and lowpass are separate controls");

    state.setOcclusionVolume(true);
    state.setSoundOcclusion(true);
    state.setOcclusionLowpass(true);
    std::printf("SPZR feature state: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
