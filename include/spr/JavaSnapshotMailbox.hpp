// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once
#include "spr/JavaWorldSnapshotWire.hpp"
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace sprbedrock::spr::java_snapshot {
// Single latest-value mailbox between a game-thread producer and a bridge
// worker. Opt-in only: this does not launch a JVM or make any audio decisions.
// A full consumer queue is never built; game-thread publication never waits.
class Mailbox final {
public:
    struct Frame {
        std::uint64_t epoch = 0;
        std::uint64_t tick = 0;
        std::vector<std::uint8_t> bytes;
    };
    enum class PublishResult { Published, Busy, Invalid, Stale };

    // Call from a lifecycle/control thread; monotonically increasing epoch must
    // be sent to the consumer separately before delivering frames of that epoch.
    bool beginRegion(std::uint64_t epoch) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!epoch || epoch > INT64_MAX || epoch <= epoch_) {
            pending_ = {}; active_ = false;
            return false;
        }
        epoch_ = epoch; lastTick_ = 0; hasTick_ = false; active_ = true; pending_ = {};
        return true;
    }
    // Release old world data on disconnect or world unload. A previously taken
    // frame may still be in flight: receiver MUST independently check epoch and
    // age and clear its state on disconnect. This mailbox is not authorization.
    void invalidate() {
        std::lock_guard<std::mutex> lock(mutex_);
        active_ = false; pending_ = {};
    }
    // bytes must be a frame produced by encodeFrame. Validation here checks
    // bounds and declared length; Java performs full validation on receipt.
    PublishResult tryPublish(std::uint64_t epoch, std::uint64_t tick,
                             std::vector<std::uint8_t>&& bytes) {
        constexpr std::size_t maxFrame = 4 + 52 + kMaxCells;
        if (bytes.size() < 4 + 52 || bytes.size() > maxFrame || tick > INT64_MAX)
            return PublishResult::Invalid;
        const std::uint32_t length = (std::uint32_t(bytes[0]) << 24) |
            (std::uint32_t(bytes[1]) << 16) | (std::uint32_t(bytes[2]) << 8) | bytes[3];
        if (length != bytes.size() - 4 || bytes[4] != 'S' || bytes[5] != 'P' ||
            bytes[6] != 'W' || bytes[7] != '1' || bytes[8] != 0 || bytes[9] != 0 ||
            bytes[10] != 0 || bytes[11] != kVersion) return PublishResult::Invalid;
        const auto read64 = [&bytes](std::size_t offset) noexcept {
            std::uint64_t value = 0;
            for (std::size_t i = 0; i < 8; ++i) value = (value << 8) | bytes[offset + i];
            return value;
        };
        // The metadata used by the queue must identify the actual payload.
        if (read64(12) != epoch || read64(20) != tick) return PublishResult::Invalid;
        std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return PublishResult::Busy;
        if (!active_ || epoch != epoch_ || (hasTick_ && tick <= lastTick_))
            return PublishResult::Stale;
        pending_.epoch = epoch; pending_.tick = tick; pending_.bytes = std::move(bytes);
        lastTick_ = tick; hasTick_ = true;
        return PublishResult::Published;
    }
    // Worker only. The caller owns the returned data after the lock is released.
    bool take(Frame& out) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_ || pending_.bytes.empty()) return false;
        out = std::move(pending_); pending_ = {};
        return true;
    }
private:
    std::mutex mutex_;
    std::uint64_t epoch_ = 0, lastTick_ = 0;
    bool active_ = false, hasTick_ = false;
    Frame pending_;
};
}
