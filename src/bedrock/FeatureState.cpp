// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "bedrock/FeatureState.hpp"

#include <algorithm>

namespace sprbedrock::bedrock {
namespace {
// With the effect enabled, a fully blocked direct sound retains 35% gain.
// Clear-path audio is unchanged; the setting is a module toggle, not a slider.
constexpr float kOccludedRemainingGain = 0.35f;
}

FeatureState& FeatureState::instance() noexcept {
    static FeatureState state;
    return state;
}

FeatureSnapshot FeatureState::get() const noexcept {
    return {reverb_.load(std::memory_order_relaxed),
            echo_.load(std::memory_order_relaxed),
            occlusion_.load(std::memory_order_relaxed),
            doppler_.load(std::memory_order_relaxed),
            soundOcclusion_.load(std::memory_order_relaxed),
            occlusionVolume_.load(std::memory_order_relaxed),
            occlusionLowpass_.load(std::memory_order_relaxed),
            rtAudio_.load(std::memory_order_relaxed),
            hrtf_.load(std::memory_order_relaxed)};
}

spr::SoundPhysicsConfig FeatureState::applyTo(spr::SoundPhysicsConfig config) const noexcept {
    const auto state = get();
    config.soundOcclusion = state.occlusion && state.soundOcclusion;
    config.occlusionVolume = state.occlusionVolume ? kOccludedRemainingGain : 1.0f;
    config.occlusionLowpass = state.occlusion && state.occlusionLowpass;
    return spr::validated(config);
}

void FeatureState::setReverb(bool v) noexcept { reverb_.store(v, std::memory_order_relaxed); }
void FeatureState::setEcho(bool v) noexcept { echo_.store(v, std::memory_order_relaxed); }
void FeatureState::setOcclusion(bool v) noexcept { occlusion_.store(v, std::memory_order_relaxed); }
void FeatureState::setDoppler(bool v) noexcept { doppler_.store(v, std::memory_order_relaxed); }
void FeatureState::setSoundOcclusion(bool v) noexcept { soundOcclusion_.store(v, std::memory_order_relaxed); }
void FeatureState::setOcclusionVolume(bool v) noexcept {
    occlusionVolume_.store(v, std::memory_order_relaxed);
}
void FeatureState::setOcclusionLowpass(bool v) noexcept { occlusionLowpass_.store(v, std::memory_order_relaxed); }
void FeatureState::setRtAudio(bool v) noexcept { rtAudio_.store(v, std::memory_order_relaxed); }
void FeatureState::setHrtf(bool v) noexcept { hrtf_.store(v, std::memory_order_relaxed); }

} // namespace sprbedrock::bedrock
