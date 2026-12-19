// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include <atomic>
#include <cstdint>

namespace sprbedrock::audio {

struct FmodChannelKinematics {
    float x = 0.0f, y = 0.0f, z = 0.0f;
    float vx = 0.0f, vy = 0.0f, vz = 0.0f;
    bool hasVelocity = false;
    double timeSeconds = 0.0;
};

// Raw FMOD listener pose needed to transform world-space source positions into the
// listener's head-relative frame for the OpenAL Soft HRTF renderer. forward/up are normalized
// and orthogonalized by FmodSourceTap before publication.
struct FmodListenerPose {
    float x = 0.0f, y = 0.0f, z = 0.0f;
    float vx = 0.0f, vy = 0.0f, vz = 0.0f;
    float forwardX = 0.0f, forwardY = 0.0f, forwardZ = 1.0f;
    float upX = 0.0f, upY = 1.0f, upZ = 0.0f;
    bool hasOrientation = false;
};

struct FmodSourceTapSnapshot {
    std::uint64_t playSoundCalls = 0;
    std::uint64_t positionedSources = 0;
    std::uint64_t listenerUpdates = 0;
    std::uintptr_t lastChannel = 0;
    float sourceX = 0.0f, sourceY = 0.0f, sourceZ = 0.0f;
    float listenerX = 0.0f, listenerY = 0.0f, listenerZ = 0.0f;
    float listenerVx = 0.0f, listenerVy = 0.0f, listenerVz = 0.0f;
    FmodListenerPose listenerPose{};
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
    // Clears world-only 3D timestamps and un-drained pending channels on world exit so
    // returning to the main menu never carries stale world activity (preserves lastUi).
    static void clearWorldActivity() noexcept;
    // Same monotonic clock the UI timestamp is taken from, so a delta between the two
    // is meaningful. Exposed rather than duplicated to keep one clock authority.
    static std::uint64_t nowMonotonicNs() noexcept;
    // Latest listener pose captured by set3DListenerAttributes. `hasOrientation` is
    // false until valid forward/up vectors have been observed for listener zero.
    static FmodListenerPose listenerPose() noexcept;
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
    // Lock-free drain of ALL newly spawned explicit 3D channels (never drops multi-sound
    // same-tick bursts and never replays stale finished handles).
    static void drainPendingChannels(void (*visitor)(void* channel) noexcept) noexcept;
    // Lock-free lookup and incremental drain of per-channel 3D position + velocity
    // captured in ChannelControl::set3DAttributes for occlusion and Doppler tracking.
    static bool findChannelPosition(void* channel, float& x, float& y, float& z) noexcept;
    // Recent FMOD sound name for an explicit 3D channel (written once in the
    // playSound detour; consumed by the accessibility sound visualization to
    // class dots by sound type). False when the name was never captured.
    static bool findChannelSoundName(void* channel, char* out, int capacity) noexcept;
    static bool findChannelKinematics(void* channel, FmodChannelKinematics& out) noexcept;
    // Read the FMOD source's distance attenuation bounds so the replacement HRTF
    // renderer can preserve that source's near/far falloff instead of assuming 1 unit.
    static bool channel3DMinMaxDistance(void* channel, float& minDistance,
                                        float& maxDistance) noexcept;
    // Applies an RT Audio reflected position through FMOD's original wrapper, bypassing
    // the set3DAttributes detour so the game's unreflected source pose remains cached.
    static bool applyRtAudioPosition(void* channel, float x, float y, float z) noexcept;
    static void drainChannelPositions(
        void (*visitor)(void* channel, float x, float y, float z) noexcept) noexcept;
    static void drainChannelKinematics(
        void (*visitor)(void* channel, const FmodChannelKinematics& kin) noexcept) noexcept;
#if defined(SPZR_HOST_TEST)
    // Host-test seams exercising the exact lock-free 3D channel & kinematics rings.
    static void recordWorld3DChannelForTest(void* channel) noexcept;
    static void recordChannel3DForTest(void* channel, float x, float y, float z,
                                       float vx, float vy, float vz, bool hasVel,
                                       double timeSec) noexcept;
    static void recordListenerPoseForTest(const FmodListenerPose& pose) noexcept;
    static void resetChannelRingsForTest() noexcept;
#endif
    static FmodSourceTapSnapshot snapshot() noexcept;
};

} // namespace sprbedrock::audio
