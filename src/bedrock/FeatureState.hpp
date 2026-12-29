// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include "spr/AcousticEvaluator.hpp"
#include "spr/RayMasterSettings.hpp"
#include "spr/SoundPhysicsConfig.hpp"

#include <atomic>

namespace sprbedrock::bedrock {

// Room reverb character selected on the RT Audio (Beta) card.
//  Legacy  - baseline SPR room reverb, bit-identical to the shipped mix
//            (no SPP room probe, baseline EFX reflection voicing).
//  Modern  - SPP-style enhanced reverb: the retained SPP room probe runs and
//            its measured early/late returns shape the EAX early-reflection
//            cluster, late delay, visibility gain modulation and size blend.
// Only meaningful while RT Audio (Beta) is on; RT Audio off forces Legacy
// behavior regardless of this setting.
enum class ReverbType : unsigned { Legacy = 0, Modern = 1 };
// Mode type on the RT Audio card - who drives the reverb while Reverb type
// is Modern. Hybrid = the shipped blend (SPR evaluator is the authority,
// the SPP probe modulates it). Spr = SPP probe off, pure SPR voicing.
// Spp = SPP ways: the probe's measured RT60/diffuse/port drive decay,
// density and echo while the SPR evaluator still gates authorization.
// Independent of reverbType so Legacy (baseline voicing) stays untouched;
// only meaningful under Modern. Persisted with the RT Audio settings.
enum class RtAudioMode : unsigned { Hybrid = 0, Spr = 1, Spp = 2 };

// RT Audio (Beta) acoustic mode: the per-sound physics model itself, independent of the
// reverb type and of the SPR/SPP authority above. Legacy (default) = the shipped
// acoustics, unchanged. Realistic = the physics-based upgrades (real travel time,
// inverse-square distance, per-band air absorption and wall occlusion, diffuse
// scattering, room pre-delay). See spr::AcousticMode for the full list.
using AcousticMode = spr::AcousticMode;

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
    ReverbType reverbType = ReverbType::Legacy;
    RtAudioMode rtAudioMode = RtAudioMode::Hybrid;
    AcousticMode acousticMode = AcousticMode::Legacy;
    // Accessibility sound visualization: ray-traced dots where audible sounds
    // strike surfaces (size = loudness, class = sound type). Off by default.
    bool soundVisualization = false;
    // Precise per-block collision shapes (doors, slabs, stairs, fences) for
    // occlusion and room probes. On = query the game's shape collector; Off =
    // skip the collector entirely and fall back to the simple solid check -
    // faster, but partial blocks are approximated (doors read as open,
    // slabs/stairs as full blocks). Persisted with the RT Audio settings.
    bool voxelShapes = true;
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
    void setReverbType(ReverbType value) noexcept;
    void setRtAudioMode(RtAudioMode value) noexcept;
    // Legacy (default) / Realistic. Persisted with the RT Audio settings.
    void setAcousticMode(AcousticMode value) noexcept;
    void setSoundVisualization(bool value) noexcept;
    void setVoxelShapes(bool value) noexcept;
    // Single-field read for the per-cell shape query path: building a full
    // snapshot there would load every feature atomic thousands of times per
    // frame for one boolean.
    bool voxelShapesEnabled() const noexcept {
        return voxelShapes_.load(std::memory_order_relaxed);
    }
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
    std::atomic<unsigned> reverbType_{0}; // ReverbType, 0 = Legacy
    std::atomic<unsigned> rtAudioMode_{0}; // RtAudioMode, 0 = Hybrid
    std::atomic<unsigned> acousticMode_{0}; // spr::AcousticMode, 0 = Legacy
    std::atomic<bool> soundVisualization_{false};
    std::atomic<bool> voxelShapes_{true};
    std::atomic<unsigned> rayPreset_{0};
    std::atomic<unsigned> basicRays_{32};
    std::atomic<unsigned> directionalRays_{90};
    std::atomic<unsigned> primaryRays_{24};
    std::atomic<unsigned> occlusionRays_{20};
};

bool registerFeatureModules() noexcept;
void unregisterFeatureModules() noexcept;

} // namespace sprbedrock::bedrock
