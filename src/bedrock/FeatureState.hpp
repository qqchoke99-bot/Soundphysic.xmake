// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include "spr/AcousticEvaluator.hpp"
#include "spr/RayMasterSettings.hpp"
#include "spr/SoundPhysicsConfig.hpp"

#include <atomic>

namespace sprbedrock::bedrock {

struct FeatureSnapshot {
    bool reverb = true;
    bool echo = true;
    bool occlusion = true;
    bool doppler = true;
    bool soundOcclusion = true;
    bool occlusionVolume = true; // independent EFX module; fixed remaining-gain preset
    bool occlusionLowpass = true;
    // Opt-in ray-traced early reflections (RT Audio, beta). Off by default: it is the
    // one toggle that deliberately changes how the mix sounds, so SPZR behaves exactly
    // as it does today until the user asks for it.
    bool rtAudio = false;
    bool hrtf = false;
    spr::RayPreset rayPreset = spr::RayPreset::Default;
    spr::RayCounts customRayCounts{};
    spr::RayCounts effectiveRayCounts() const noexcept { return spr::rayCountsForPreset(rayPreset, customRayCounts); }

    constexpr spr::OcclusionModeFlags occlusionModes() const noexcept {
        return {occlusion, soundOcclusion, occlusionLowpass, occlusionVolume};
    }
};

// UI-thread writes; readers take a lock-free snapshot from game/audio adapters.
class FeatureState final {
public:
    static FeatureState& instance() noexcept;
    FeatureSnapshot get() const noexcept;
    spr::SoundPhysicsConfig applyTo(spr::SoundPhysicsConfig config) const noexcept;

    void setReverb(bool value) noexcept;
    void setEcho(bool value) noexcept;
    void setOcclusion(bool value) noexcept;
    void setDoppler(bool value) noexcept;
    void setSoundOcclusion(bool value) noexcept;
    void setOcclusionVolume(bool value) noexcept;
    void setOcclusionLowpass(bool value) noexcept;
    void setRtAudio(bool value) noexcept;
    void setHrtf(bool value) noexcept;
    void setRayPreset(spr::RayPreset preset) noexcept;
    void setCustomRayCounts(spr::RayCounts counts) noexcept;

private:
    std::atomic<bool> reverb_{true};
    std::atomic<bool> echo_{true};
    std::atomic<bool> occlusion_{true};
    std::atomic<bool> doppler_{true};
    std::atomic<bool> soundOcclusion_{true};
    std::atomic<bool> occlusionVolume_{true};
    std::atomic<bool> occlusionLowpass_{true};
    std::atomic<bool> rtAudio_{false};
    std::atomic<bool> hrtf_{false};
    std::atomic<unsigned> rayPreset_{0};
    std::atomic<unsigned> basicRays_{32};
    std::atomic<unsigned> directionalRays_{90};
    std::atomic<unsigned> primaryRays_{24};
    std::atomic<unsigned> occlusionRays_{20};
};

bool registerFeatureModules() noexcept;
void unregisterFeatureModules() noexcept;

} // namespace sprbedrock::bedrock
