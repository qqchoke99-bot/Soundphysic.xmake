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
// source, its own auxiliary sends and its own measured acoustics.
//
// The design decision that makes it safe: each source contributes only its WET
// return. The direct path of every source is muted (AL_DIRECT_FILTER, gain 0), so
// the renderer adds reverb and echo on top of FMOD's mix and never replaces or
// duplicates dry audio. If the renderer fails, stalls, overruns or is compiled out,
// the game sounds exactly like vanilla with no effects - never broken, never doubled.
//
// Allocation-free on the mixer thread: the mixer copies block data into a pre-sized
// ring; the worker owns every OpenAL object.
class PushSourceRenderer final {
public:
    // A ceiling on simultaneously rendered sources. FMOD can have far more active
    // channels than are worth individual EFX sends; the oldest are dropped, which
    // costs a tail rather than the whole render.
    static constexpr std::size_t kMaxSources = 32;
    static constexpr int kMaxFrames = 1024;
    static constexpr int kChannels = 2;
    static constexpr std::size_t kBatchSlots = 4;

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

    // Game thread. Ends tracking for a channel; its source is released.
    static void retire(std::uint32_t channelId) noexcept;

    // Worker thread. Renders every queued source and ADDS the wet result into `out`.
    // Called from the bridge's worker loop, which owns the loopback context.
    static void pump(float* out, int frames) noexcept;

    struct Status {
        std::uint64_t blocksSubmitted = 0;
        std::uint64_t blocksRendered = 0;
        std::uint64_t blocksDropped = 0;   // ring full: dry audio only, no wet
        std::uint32_t liveSources = 0;
        std::uint32_t sourcesRetired = 0;
        std::uint32_t sourceCapHits = 0;
        bool enabled = false;
    };
    static Status status() noexcept;
};

} // namespace sprbedrock::audio
