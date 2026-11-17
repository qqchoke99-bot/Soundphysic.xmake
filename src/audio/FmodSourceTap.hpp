#pragma once

#include <atomic>
#include <cstdint>

namespace sprbedrock::audio {

struct FmodSourceTapSnapshot {
    std::uint64_t playSoundCalls = 0;
    std::uint64_t positionedSources = 0;
    std::uint64_t listenerUpdates = 0;
    std::uintptr_t lastChannel = 0;
    float sourceX = 0.0f, sourceY = 0.0f, sourceZ = 0.0f;
    float listenerX = 0.0f, listenerY = 0.0f, listenerZ = 0.0f;
    std::uint64_t uiSoundCalls = 0;
    std::uint64_t explicit3DWorldCandidates = 0;
    std::uint64_t unknownModeCalls = 0;
    std::uint64_t lastUiSoundNs = 0; // CLOCK_MONOTONIC; supports safe wet-tail parking
    std::uint32_t lastChannelMode = 0;
    bool modeQueryAvailable = false;
    bool soundNameQueryAvailable = false;
    // Why the last install attempt failed, as plain text, plus the first four
    // instructions of the function that refused. Without these the log can only say
    // "the tap is not installed", which is what made three rounds of this expensive.
    char installFailure[128] = {};
    // The first eight instructions (32 bytes) of each wrapper. Four was not enough to
    // recognise the shape of a refusal; eight shows the frame setup as well as the
    // PC-relative instruction that caused it.
    std::uint32_t playSoundWords[8] = {};
    std::uint32_t set3DAttributesWords[8] = {};
    std::uintptr_t playSoundAddress = 0;
    std::uintptr_t set3DAttributesAddress = 0;
    std::uintptr_t listenerAddress = 0;
};

// Non-invasive first stage of the source bridge: hooks exported FMOD C++
// wrappers and records only counters/last coordinates. Never logs or allocates
// inside these method detours. This is instrumentation, not an effects route.
class FmodSourceTap final {
public:
    static bool install() noexcept;
    static void uninstall() noexcept;
    // True when a menu/UI sound was played within `windowNs`. The menu fix depends on
    // this: the master-bus DSP sees the summed mix and cannot identify individual
    // sounds, but it CAN know that a UI sound just happened, which is the only
    // information available at that point in the graph.
    static bool uiRecentlyPlayed(std::uint64_t windowNs) noexcept;
    static std::uint64_t lastUiSoundNs() noexcept;
    // Monotonic timestamp of the most recent explicit 3D world sound, used to hold
    // EFX input closed across entire menu/pause sessions while prior world tails fade.
    static std::uint64_t lastWorld3DSoundNs() noexcept;
    // Same monotonic clock the UI timestamp is taken from, so a delta between the two
    // is meaningful. Exposed rather than duplicated to keep one clock authority.
    static std::uint64_t nowMonotonicNs() noexcept;
#if defined(SPZR_HOST_TEST)
    // Test seam: records a UI or 3D world sound without needing a live FMOD playSound.
    static void noteUiSoundForTest() noexcept;
    static void noteWorld3DSoundForTest() noexcept;
    static void resetUiGateForTest() noexcept;
#endif
    static bool installed() noexcept;
    // Last FMOD::System pointer seen on any tapped call, or null before the game
    // touches audio. Used to bootstrap the master EFX bridge from the update loop
    // without hooking FMOD::System::init.
    static void* latestSystem() noexcept;
    // Most recent 3D world channel seen by the playSound tap (for diagnostics), plus
    // a one-shot consumer so FmodSourceOcclusion never re-adopts stale finished handles.
    static void* latestChannel() noexcept;
    static void* consumePendingChannel() noexcept;
    // Lock-free lookup and incremental drain of per-channel 3D coordinates captured
    // in ChannelControl::set3DAttributes so FmodSourceOcclusion tracks real world sources.
    static bool findChannelPosition(void* channel, float& x, float& y, float& z) noexcept;
    static void drainChannelPositions(
        void (*visitor)(void* channel, float x, float y, float z) noexcept) noexcept;
    static FmodSourceTapSnapshot snapshot() noexcept;
};

} // namespace sprbedrock::audio
