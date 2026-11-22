// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include "audio/DopplerMath.hpp"
#include "bedrock/BedrockBlockWorld.hpp"
#include "spr/AcousticEvaluator.hpp"
#include "spr/RoomAcousticController.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

namespace sprbedrock::bedrock {

struct RuntimeState {
    bool hookInstalled = false;
    bool worldAvailable = false;
    bool haveListener = false;
    spr::Vec3 listener{};
    std::uint64_t frames = 0;
};

class BedrockRuntime final {
public:
    static BedrockRuntime& instance() noexcept;
    bool load() noexcept;
    bool enable() noexcept;
    bool disable() noexcept;
    bool unload() noexcept;
    bool isHookActive() const noexcept {
        return hookInstalled_.load(std::memory_order_acquire) &&
               enabled_.load(std::memory_order_acquire);
    }
    RuntimeState state() const noexcept;
    BedrockBlockWorld& world() noexcept { return world_; }
    // Invoked only by the ClientInstanceUpdate detour, on Bedrock's game thread.
    void onClientUpdate(void* clientInstance) noexcept;
    void pumpAudioWithoutHook() noexcept;
    // Writes the full state table to the diagnostic log and logcat. Callable from
    // any mod thread; the runtime only reads atomics.
    void dumpDiagnostics(const char* reason) noexcept;

private:
    BedrockRuntime() = default;
    void watcher() noexcept;
    bool installHook() noexcept;
    void removeHook() noexcept;

    std::atomic<bool> loaded_{false};
    std::atomic<bool> enabled_{false};
    std::atomic<bool> stopWatcher_{false};
    std::atomic<bool> hookInstalled_{false};
    std::atomic<bool> menuRegistered_{false};
    bool menuGaveUp_ = false;
    int menuAttempts_ = 0;
    static constexpr int kMenuAttemptLimit = 25; // ~5 s at the watcher cadence
    bool audioSelfInitLogged_ = false;
    std::uint64_t audioPumpFrame_ = 0;
    // Watcher state: the retry loop runs every 200 ms, so diagnostics and warnings
    // are gated on state changes instead of firing on every attempt.
    bool diagnosedMissingModule_ = false;
    bool diagnosedMissingSignature_ = false;
    bool diagnosedHookRejected_ = false;
    bool announcedScanPossible_ = false;
    std::atomic<bool> haveListener_{false};
    std::atomic<void*> clientInstance_{nullptr};
    std::atomic<void*> region_{nullptr};
    std::atomic<void*> player_{nullptr};
    std::atomic<double> listenerX_{0.0};
    std::atomic<double> listenerY_{0.0};
    std::atomic<double> listenerZ_{0.0};
    std::atomic<std::uint64_t> frames_{0};
    std::thread watcherThread_;
    BedrockBlockWorld world_;
    spr::RoomAcousticController roomController_{};
    audio::doppler::VelocityTracker listenerVelocity_{};
    spr::OcclusionModeFlags lastOcclusionModes_{};
    bool hadOcclusionModeSnapshot_ = false;
    bool wasAnyPerSourceActive_ = false;
    bool wasRtAudioActive_ = false;
    bool hadValidAcousticInputs_ = false;
    // Set once a real room has been published, so a later empty measurement can hold the
    // last good room instead of collapsing to silence.
    bool havePublishedRoom_ = false;
    float lastPublishedWet_ = 0.0f;
    bool haveLastMeasuredPos_ = false;
    spr::Vec3 lastMeasuredPos_{};
    std::chrono::steady_clock::time_point nextMeasurement_{};
};

} // namespace sprbedrock::bedrock
