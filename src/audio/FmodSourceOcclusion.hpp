#pragma once

#include <atomic>
#include <cstdint>

#include "spr/AcousticEvaluator.hpp"
#include "spr/SoundPhysicsConfig.hpp"

namespace sprbedrock::audio {

struct FmodSourceOcclusionStatus {
    std::uint32_t attachedSources = 0;
    std::uint64_t processedBlocks = 0;
    std::uint64_t evaluatedSources = 0;
    float lastGain = 1.0f;
    float lastCutoff = 1.0f;
};

// Per-source DSP that applies SPR occlusion to individual FMOD channels.
//
// Kept separate from FmodMasterEfxBridge on purpose: occlusion is a per-source
// property (direct gain + lowpass) while reverb/echo are bus effects on the master
// group. Splitting them is what lets "Occlusion Volume" be toggled without
// disturbing the reverb tail.
//
// The DSP read callback never touches the world; it only ramps toward a target
// published by update() from the game thread.
class FmodSourceOcclusion final {
public:
    static bool attach(void* fmodSystem, void* channel) noexcept;
    // Idempotent wrapper around attach() for a channel the tap just surfaced.
    static bool adoptChannel(void* fmodSystem, void* channel) noexcept;
    static void detach(void* channel) noexcept;
    static void stop() noexcept;
    static void setListenerPosition(spr::Vec3 position) noexcept;
    static void setSourcePosition(void* channel, spr::Vec3 position) noexcept;
    // Game thread: evaluates the world for every attached source and publishes
    // new gain/cutoff targets. Bounded by config.maxOcclusionRays.
    static void update(const spr::IBlockWorld& world, const spr::SoundPhysicsConfig& config) noexcept;
    static FmodSourceOcclusionStatus status() noexcept;
};

} // namespace sprbedrock::audio
