// SPDX-License-Identifier: GPL-3.0-only AND MIT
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
    // Attaches a tap to `channel` (idempotent if `channel` already has an active tap).
    // Returns the tap id, or 0 if this channel cannot be tapped.
    static std::uint32_t attach(void* fmodSystem, void* channel, void* fmodDsp) noexcept;

    // Attaches a tap for a brand-new `playSound` 3D channel, retiring any stale tap
    // that previously occupied the same recycled FMOD channel pointer.
    static std::uint32_t attachFresh(void* fmodSystem, void* channel) noexcept;

    // Detaches by tap id or raw channel pointer. Safe to call from game/audio threads.
    static void detach(std::uint32_t tapId) noexcept;
    static void detachChannel(void* channel) noexcept;

    // Detaches and releases all active channel taps and clears streaming 3D activity
    // (invoked on world exit / runtime disable so menus never retain world state).
    static void stop() noexcept;

    // Tap id for a raw FMOD channel handle, or 0 if that channel has no active tap.
    // Purely a lookup: it lets a caller that already holds a channel pointer reach the
    // renderer's per-channel slot without threading ids through the playSound hook.
    static std::uint32_t tapIdForChannel(void* channel) noexcept;
    // Marks a channel as having a current per-source HRTF position in the renderer.
    // The FMOD mixer callback reads this atomically before replacing the dry path.
    static void setHrtfRoutable(void* channel, bool routable) noexcept;

    // Re-appends this channel's tap DSP at the TAIL of its DSP chain.
    // addDSP(-1) always appends, so the first DSP attached sits closest to the source.
    // The tap mutes the channel whenever HRTF owns it, therefore any DSP that must
    // shape the audio the renderer receives (occlusion, Doppler) has to sit UPSTREAM of
    // the tap. That is the attach order on the new-channel path; this call re-establishes
    // it for a channel whose tap was attached first, i.e. when occlusion adopts an
    // already-streaming 3D channel (music disc, or occlusion enabled mid-sound).
    static bool moveToTail(void* channel) noexcept;

    // Visits every currently active 3D channel handle (invoked outside the tap lock)
    // so FmodSourceOcclusion can adopt already-streaming sounds such as music discs.
    static void forEachActiveChannel(void (*visitor)(void* channel) noexcept) noexcept;

    // Monotonic timestamp (same clock as FmodSourceTap::nowMonotonicNs) of the most
    // recent mix block where an active explicit-3D channel produced audible audio.
    // Never updated by 2D UI clicks, 2D menu/background music, or paused channels.
    static std::uint64_t lastActiveAudioNs() noexcept;
#if defined(SPZR_HOST_TEST)
    static void resetActiveAudioForTest() noexcept;
#endif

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
