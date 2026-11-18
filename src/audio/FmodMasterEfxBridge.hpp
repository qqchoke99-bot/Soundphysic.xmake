#pragma once

#include <atomic>
#include <cstdint>

#include "spr/AcousticEvaluator.hpp"

namespace sprbedrock::audio {

struct FmodMasterEfxStatus {
    bool workerReady = false;
    bool dspAttached = false;
    bool inputPermitted = false;
    bool tailActive = false;
    float outputPermission = 0.0f;
    float commandedWet = 0.0f;
    float appliedRoomDecay = 0.0f;
    float appliedRoomDensity = 0.0f;
    std::int64_t acousticsAgeMs = -1;
    int sampleRate = 0;
    int auxiliarySends = 0;
    std::uint64_t processedBlocks = 0;
    std::uint64_t dryOnlyBlocks = 0;
    std::uint64_t queueOverruns = 0;
    std::uint64_t acousticUpdates = 0;
    // Blocks rendered while permission was withheld (sends forced silent).
    std::uint64_t failClosedBlocks = 0;
    // Blocks whose sends were muted because a menu/UI sound had just played.
    std::uint64_t uiGateBlocks = 0;
    std::uint64_t uiCallbackBypassBlocks = 0;
    bool uiGateActive = false;
    std::uint64_t uiGateEvaluations = 0;
    std::uint64_t uiGateLastDeltaNs = 0;
    float lastReverbSend = -1.0f;
    float lastEchoSend = -1.0f;
    int wiredSends = 0;
    bool echoWired = false;
    bool reverbWired = false;
    bool perSourceEnabled = false;
    std::uint32_t perSourceLive = 0;
    std::uint64_t perSourceRendered = 0;
    std::uint64_t perSourceSuppressed = 0;
    std::uint64_t perSourceDropped = 0;
#if !defined(SPZR_NEWER_SUPPORT)
    float appliedPitchRatio = 1.0f;
    bool underwaterActive = false;
    float underwaterSubmersion = 0.0f;
#endif
};

// Hybrid FMOD -> OpenAL Soft EFX bridge: a verified FMOD master DSP boundary copies
// live FMOD dry audio through untouched at zero latency while feeding a bounded
// lock-free queue to an ALC_SOFT_loopback worker. The worker renders pure wet EFX
// (EAXReverb + Echo, plus per-source wet returns) and sums the permission-gated wet
// return onto subsequent blocks. No ALC/AL calls occur in FMOD's mixer callback.
class FmodMasterEfxBridge final {
public:
    static void observeSystem(void* fmodSystem) noexcept;
    // Game/update thread: publishes the current reverb/echo toggle state and wet
    // target from the acoustic controller, and attaches the master DSP once ready.
    static void tick(void* fmodSystem, bool reverb, bool echo, float environmentWet) noexcept;
    // How long sends stay muted after a menu/UI sound, in milliseconds.
    static void setUiGateWindowMs(std::uint32_t milliseconds) noexcept;

    static void publishAcoustics(const spr::AcousticResult& acoustics) noexcept;
    // Explicitly withdraws active world acoustic permission (e.g. leaving a world or
    // losing a valid region). Stops new effect input immediately while allowing any
    // already-running tail to decay inside the bounded permission window.
    static void clearAcoustics() noexcept;

    // Publishes measured room shape (T60 decay, modal density, HF damping).
    static void publishRoomShape(float decaySeconds, float density, float gainHF) noexcept;
#if !defined(SPZR_NEWER_SUPPORT)
    // OG 1.26.52 "Water Drowning Effect": game-thread heartbeat update (auto-expires
    // within 450 ms if ticks ever pause/stall, and never affects UI/menu sounds).
    static void setUnderwaterSubmersion(bool submerged, bool immediateClear = false) noexcept;
    static void clearUnderwater() noexcept;
#endif
    static void stop() noexcept;
    static bool attached() noexcept;
    static FmodMasterEfxStatus status() noexcept;
};

} // namespace sprbedrock::audio
