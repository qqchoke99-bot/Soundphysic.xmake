#pragma once

#include <atomic>
#include <cstdint>

#include "spr/AcousticEvaluator.hpp"

namespace sprbedrock::audio {

struct FmodMasterEfxStatus {
    bool workerReady = false;
    bool dspAttached = false;
    int sampleRate = 0;
    int auxiliarySends = 0;
    std::uint64_t processedBlocks = 0;
    std::uint64_t dryOnlyBlocks = 0;
    std::uint64_t queueOverruns = 0;
    std::uint64_t acousticUpdates = 0;
    // Blocks rendered with no measurement available. Equal to processedBlocks means
    // every block ran fail-closed, i.e. the effects were never driven by the world.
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
    std::uint64_t perSourceDropped = 0;
};

// Experimental hybrid beta: a verified FMOD master DSP boundary feeds a bounded
// lock-free block queue; a worker applies genuine OpenAL Soft EFX in
// ALC_SOFT_loopback and returns the processed mix one block later. No ALC/AL calls
// occur in FMOD's mixer callback. If any stage fails, FMOD dry audio passes.
class FmodMasterEfxBridge final {
public:
    static void observeSystem(void* fmodSystem) noexcept;
    // Game/update thread: publishes the current reverb/echo state and installs the
    // master DSP once the worker is ready.
    static void tick(void* fmodSystem, bool reverb, bool echo, float environmentWet) noexcept;
    // Game thread: hands the latest measured room to the worker, which applies it to
    // the loopback source's sends before each render.
    // How long the sends stay muted after a menu/UI sound, in milliseconds. The master
    // bus cannot identify individual sounds, so this window is what stops reverb and
    // echo landing on menu clicks and button presses.
    static void setUiGateWindowMs(std::uint32_t milliseconds) noexcept;

    static void publishAcoustics(const spr::AcousticResult& acoustics) noexcept;

    // Publishes the shape of the room, derived from an environment measurement.
    // Separate from publishAcoustics because the two answer different questions: the
    // room is how the space sounds, the acoustics are how loud this moment is. A room
    // measured once per second would otherwise be re-sent with every block.
    // decaySeconds <= 0 clears the shape back to fail-closed.
    static void publishRoomShape(float decaySeconds, float density, float gainHF) noexcept;
    static void stop() noexcept;
    static bool attached() noexcept;
    static FmodMasterEfxStatus status() noexcept;
};

} // namespace sprbedrock::audio
