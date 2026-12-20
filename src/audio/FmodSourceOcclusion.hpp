// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include <cstdint>

#include "spr/AcousticEvaluator.hpp"
#include "spr/SoundPhysicsConfig.hpp"

namespace sprbedrock::spr { struct SourceReflectionPaths; }
namespace sprbedrock::audio {

struct FmodSourceOcclusionStatus {
    std::uint32_t attachedSources = 0;
    std::uint64_t processedBlocks = 0;
    std::uint64_t evaluatedSources = 0;
    std::uint64_t dopplerUpdates = 0;
    float lastGain = 1.0f;
    float lastCutoff = 1.0f;
    float lastDopplerPitch = 1.0f;
    bool pitchControlAvailable = false;
    std::uint32_t rtTrackedSources = 0;
    std::uint32_t rtRedirectedSources = 0;
    std::uint64_t rtRaycasts = 0;
    std::uint64_t rtSourceReflectionSamples = 0;
    std::uint64_t rtEarlyReturns = 0;
    std::uint64_t rtLateReturns = 0;
    std::uint64_t rtReflectedEvaluations = 0;
    std::uint64_t rtPositionWrites = 0;
    std::uint64_t rtSet3DRedirects = 0;
    float rtLastOffsetMeters = 0.0f;
    float rtLastSourceX = 0.0f, rtLastSourceY = 0.0f, rtLastSourceZ = 0.0f;
    float rtLastReflectedX = 0.0f, rtLastReflectedY = 0.0f, rtLastReflectedZ = 0.0f;
};

// Per-source FMOD channel processor that applies:
//  1. All SPZR direct-path occlusion modes (Occlusion master, Sound Occlusion
//     multi-wall attenuation, Occlusion Lowpass 2-pole frequency muffling, and
//     independent Occlusion Volume direct-loudness scaling), and
//  2. Physical 3D radial-velocity Doppler pitch shifting (for both moving sources
//     and moving listeners) controlled by the Doppler Effect module.
//
// Kept separate from FmodMasterEfxBridge on purpose: occlusion and Doppler are
// per-source 3D properties while reverb/echo are bus effects on the master group.
// 2D UI/menu sounds are never attached. The mixer read callback never allocates,
// locks, logs, or touches world memory.
class FmodSourceOcclusion final {
public:
    static bool attach(void* fmodSystem, void* channel) noexcept;
    // Fast audio-thread entry called from playSoundDetour on explicit 3D channels:
    // attaches immediately while paused when in-world processing is armed, without
    // formatting logs or touching world state.
    static bool attachIfArmed(void* fmodSystem, void* channel) noexcept;
    static void setArmed(bool armed) noexcept;
    static bool isArmed() noexcept;

    // Idempotent wrapper around attach() for channels drained on the game thread.
    static bool adoptChannel(void* fmodSystem, void* channel) noexcept;
    static void detach(void* channel) noexcept;
    static void stop() noexcept;

    static void setListenerPosition(spr::Vec3 position) noexcept;
    static void setListenerKinematics(spr::Vec3 position, spr::Vec3 velocity,
                                      double nowSeconds) noexcept;
    static void setSourcePosition(void* channel, spr::Vec3 position) noexcept;
    static void setSourceKinematics(void* channel, spr::Vec3 position,
                                    spr::Vec3 velocity, bool hasExplicitVelocity,
                                    double nowSeconds) noexcept;

    // True when at least one attached channel has received its 3D position and is
    // waiting for its immediate first-frame occlusion evaluation.
    static bool hasPendingInitialOcclusion() noexcept;

    // Resets direct occlusion gain/cutoff to unity on all attached slots without
    // detaching channels (used when occlusion is turned off while Doppler stays on).
    static void clearOcclusionTargets() noexcept;
    // Retrieve the latest per-channel occlusion for the pre-occlusion wet tap.
    static bool channelOcclusion(void* channel, float& gain, float& cutoff) noexcept;
    // Returns only a fresh RT Audio measurement for this channel.
    static bool channelReflection(void* channel, spr::SourceReflectionPaths& out) noexcept;

    // Invalidates cached per-source reflection measurements when the bound
    // game region/world changes (region A -> region B while channels stay
    // attached). Must be called on region transitions and world teardown.
    static void notifyWorldChanged() noexcept;

    // Game thread: evaluates direct world obstruction for attached 3D sources and
    // publishes gain/cutoff targets honoring all active occlusion toggles.
    static void update(const spr::IBlockWorld& world,
                       const spr::SoundPhysicsConfig& config,
                       spr::OcclusionModeFlags modes,
                       bool rayDirectionEnabled = false,
                       std::uint32_t rayBudgetLimit = 448u) noexcept;
    // Lock-free query used by the FMOD set3DAttributes detour to forward the game's
    // source pose as the ray-cast reflected position while retaining the original pose.
    static bool rtAudioRedirectPosition(void* channel, float& x, float& y,
                                        float& z) noexcept;
    static void clearRtAudioRedirects() noexcept;
    static void update(const spr::IBlockWorld& world,
                       const spr::SoundPhysicsConfig& config) noexcept;

    // Game thread: updates smoothed 3D Doppler pitch ratio on all attached channels
    // (or cleanly restores original base pitch when dopplerEnabled is false).
    static void updateDoppler(double nowSeconds, bool dopplerEnabled) noexcept;

#if defined(SPZR_HOST_TEST)
    // Forces the built-in dual-grain DSP pitch-shifter fallback even when FMOD
    // ChannelControl::setPitch is present so host PCM tests verify both paths.
    static void setForceDspDopplerForTest(bool force) noexcept;
#endif

    static FmodSourceOcclusionStatus status() noexcept;
};

} // namespace sprbedrock::audio
