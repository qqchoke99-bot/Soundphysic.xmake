#include "spr/SoundPhysicsConfig.hpp"
#include "spr/ReverbBands.hpp"
#include <cstdio>

int main() {
    using sprbedrock::spr::SoundPhysicsConfig;
    int checks = 0;
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        ++checks;
        if (!ok) {
            ++failures;
            std::fprintf(stderr, "FAIL: %s\n", name);
        }
    };

    SoundPhysicsConfig defaults;
    check(defaults.enabled, "SPR enabled default preserved");
    check(defaults.environmentEvaluationRayCount == 32, "SPR ray count default preserved");
    check(defaults.environmentEvaluationRayBounces == 4, "SPR bounce count default preserved");
    check(!defaults.unsafeLevelAccess, "Bedrock port defaults to safe world access");

    SoundPhysicsConfig invalid;
    invalid.attenuationFactor = -2.0f;
    invalid.environmentEvaluationRayCount = 1000;
    invalid.environmentEvaluationRayBounces = 0;
    invalid.maxOcclusionRays = 0;
    invalid.underwaterFilter = 2.0f;
    invalid.unsafeLevelAccess = true;
    const auto safe = sprbedrock::spr::validated(invalid);
    check(safe.attenuationFactor == 0.1f, "attenuation lower bound");
    check(safe.environmentEvaluationRayCount == 64, "ray work upper bound");
    check(safe.environmentEvaluationRayBounces == 2, "bounce lower bound");
    check(safe.maxOcclusionRays == 1, "occlusion ray lower bound");
    check(safe.underwaterFilter == 1.0f, "underwater filter clamp");
    check(!safe.unsafeLevelAccess, "unsafe live-world mode disabled by Bedrock adapter");

    const auto bands = sprbedrock::spr::makeReverbBands(defaults);
    check(bands[0].decayTime == 0.15f && bands[0].reflectionsGain == 2.5f,
          "SPR reverb band zero preset matches upstream");
    check(bands[1].decayTime == 0.55f && bands[1].reflectionsGain == 0.2f,
          "SPR reverb band one preset matches upstream");
    check(bands[2].decayTime == 1.68f && bands[2].density == 0.1f,
          "SPR reverb band two preset matches upstream");
    check(bands[3].decayTime == 4.142f && bands[3].gainHF == 0.89f,
          "SPR reverb band three preset matches upstream");
    check(bands[0].gain > 0.0f && bands[0].gain < bands[2].gain,
          "global SPR reverb multiplier is applied");

    std::printf("SPR config source-port checks: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
