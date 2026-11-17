#pragma once

#include <atomic>
#include <cstdint>

namespace sprbedrock::audio {

// A per-channel FMOD DSP that hands one channel's audio to the OpenAL renderer.
//
// This is the piece that makes per-source sends possible at all. The master-bus path
// only ever sees FMOD's final stereo sum, which is why SPZR could not give two sounds
// different rooms. Attaching a DSP to the *channel* instead captures that one sound
// before it is summed, and its read callback is the only place the data exists.
//
// Threading: FMOD's callback runs on the mixer thread and must not allocate, log, or
// touch OpenAL. It copies into a pre-sized ring and returns; the bridge's worker does
// everything else. If the ring is full the callback returns immediately and the sound
// keeps playing dry with no wet contribution.
class FmodChannelTap final {
public:
    // Attaches a tap to `channel`. Called from the game thread; the DSP itself is
    // created through FMOD's own API, which serialises internally.
    // Returns the tap id, or 0 if this channel cannot be tapped.
    static std::uint32_t attach(void* fmodSystem, void* channel, void* fmodDsp) noexcept;

    // Detaches by tap id. Safe to call from the game thread at any time.
    static void detach(std::uint32_t tapId) noexcept;

    struct Status {
        std::uint32_t activeTaps = 0;
        std::uint64_t callbacks = 0;
        std::uint64_t ringFull = 0;
        std::uint64_t attachFailures = 0;
        std::uint32_t capHits = 0;
    };
    static Status status() noexcept;

    // The floating DSP ABI object, exposed so the bridge can build the description
    // once instead of duplicating the layout.
    static const void* description() noexcept;
};

} // namespace sprbedrock::audio
