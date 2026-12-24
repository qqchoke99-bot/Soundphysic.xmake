// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include <array>
#include <atomic>
#include <cstdint>

#include "spr/AcousticEvaluator.hpp"

namespace sprbedrock::audio {

// Per-source OpenAL rendering: the 1:1 counterpart of what an FMOD mod does per
// channel.
//
// The master-bus path copies FMOD's already-summed stereo and processes it as one
// signal. That cannot express per-source sends, so every sound shares one room and
// one global direct filter. This renderer instead gives each channel its own OpenAL
// source, its own per-source send filters and its own measured acoustics.
//
// Each source contributes only its WET return. The direct path of every source is
// muted (AL_DIRECT_FILTER, gain 0), so the renderer adds reverb and echo on top of
// FMOD's mix and never replaces or duplicates dry audio. When bridge permission is
// withheld, pending source blocks are drained safely with zero send gain while any
// already-accumulated effect tails decay undisturbed.
class PushSourceRenderer final {
public:
    // Tripled 32 -> 96 on request: this is the per-source EFX ceiling (reverb
    // + echo + HRTF sends). Past it, claimOrFindLocked fails and the source's
    // blocks are dropped, i.e. the sound plays dry forever - the exact
    // "1-2 sounds bypass the EFX" symptom. Idle slots cost nothing; AL
    // sources are born lazily and OpenAL Soft allows >= 256.
    static constexpr std::size_t kMaxSources = 96;
    static constexpr int kMaxFrames = 2048;
    static constexpr int kChannels = 2;
    static constexpr std::size_t kBatchSlots = 8;

    struct Block {
        std::uint32_t channelId = 0;
        int frames = 0;
        float gain = 1.0f;
        std::array<float, kMaxFrames> mono{};
    };

    static bool start(int sampleRate) noexcept;
    static void stop() noexcept;
    static bool running() noexcept;

    // Mixer thread. Copies `frames` of a channel's audio into the batch ring for the
    // worker to render. Returns false if the ring is full, in which case the caller
    // simply keeps the dry audio.
    static bool submit(std::uint32_t channelId, const float* samples, int frames,
                       int channels, float gain) noexcept;

    // Game thread. Publishes the acoustics measured at a channel's position, which
    // the worker applies to that channel's OpenAL source before its next render.
    static void publishChannelAcoustics(std::uint32_t channelId,
                                        const spr::AcousticResult& acoustics) noexcept;
    // Game thread. Publishes the current listener-relative position used by the
    // OpenAL Soft HRTF direct renderer. Returns false when no slot exists or the pose
    // is invalid.
    static bool publishChannelHrtfPosition(std::uint32_t channelId, float x, float y,
                                           float z, float minDistance = 1.0f,
                                           float maxDistance = 1.0e7f) noexcept;
    static void clearChannelHrtfPosition(std::uint32_t channelId) noexcept;

    // User-facing state API: enabling succeeds only when the OpenAL Soft HRTF
    // loopback context initialized successfully. The default is off.
    static bool setHrtfEnabled(bool enabled) noexcept;
    static bool hrtfEnabled() noexcept;
    static bool hrtfAvailable() noexcept;

    // Game thread. Ends tracking for a channel; its source is released on the worker.
    static void retire(std::uint32_t channelId) noexcept;

    // Worker thread. Queues eligible source blocks into the shared EFX slots.
    static void pump(float* out, int frames) noexcept;
    static void pumpGated(float* out, int frames, bool allowInput, bool reverbEnabled,
                          bool echoEnabled, float reverbScale = 1.0f,
                          float* hrtfOut = nullptr) noexcept;

    struct Status {
        std::uint64_t blocksSubmitted = 0;
        std::uint64_t blocksRendered = 0;
        std::uint64_t blocksDropped = 0;      // ring full: dry audio only, no wet
        std::uint64_t blocksSuppressed = 0;   // drained silently while permission gated
        std::uint32_t liveSources = 0;
        std::uint32_t sourcesRetired = 0;
        std::uint32_t sourceCapHits = 0;
        bool enabled = false;
    };
    static Status status() noexcept;
};

} // namespace sprbedrock::audio
