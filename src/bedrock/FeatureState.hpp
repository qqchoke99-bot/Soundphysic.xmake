#pragma once

#include "spr/AcousticEvaluator.hpp"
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
#if !defined(SPZR_NEWER_SUPPORT)
    bool waterDrowning = true;   // OG 1.26.52: real-life underwater muffling & dense-water reverb kill
#endif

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
#if !defined(SPZR_NEWER_SUPPORT)
    void setWaterDrowning(bool value) noexcept;
#endif

private:
    std::atomic<bool> reverb_{true};
    std::atomic<bool> echo_{true};
    std::atomic<bool> occlusion_{true};
    std::atomic<bool> doppler_{true};
    std::atomic<bool> soundOcclusion_{true};
    std::atomic<bool> occlusionVolume_{true};
    std::atomic<bool> occlusionLowpass_{true};
#if !defined(SPZR_NEWER_SUPPORT)
    std::atomic<bool> waterDrowning_{true};
#endif
};

bool registerFeatureModules() noexcept;
void unregisterFeatureModules() noexcept;

} // namespace sprbedrock::bedrock
