// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once
#include "bedrock/BedrockBlockWorld.hpp"
#include "spr/JavaSnapshotMailbox.hpp"
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace sprbedrock::bedrock {
// Explicitly constructed only by a future bridge owner; no global instance,
// hooks, audio routing or automatic Java launch. The caller owns lifecycle and
// must send beginRegion/invalidation to the Java peer in the correct order.
class JavaSnapshotProducer final {
public:
    using Mailbox = spr::java_snapshot::Mailbox;
    using Snapshot = spr::java_snapshot::Snapshot;
    explicit JavaSnapshotProducer(const BedrockBlockWorld& world) noexcept : world_(world) {}

    // Control-thread calls; serialize with world lifecycle. World epochs must
    // increase and must never be reused during a connected Java session.
    bool beginRegion(std::uint64_t epoch) { return mailbox_.beginRegion(epoch); }
    void invalidate() { mailbox_.invalidate(); }

    // Must run on the bound game thread after beginQueryFrame(). Capturing can
    // make at most 1024 additional voxel queries; the mailbox never waits on a
    // worker. The caller chooses a smaller budget and sampling frequency.
    // On failure, caller must immediately invalidate both peers; a previously
    // published frame may otherwise remain until its receiver's age check.
    Mailbox::PublishResult capture(Snapshot& request, std::size_t queryLimit) {
        std::vector<std::uint8_t> frame;
        if (!world_.captureJavaSnapshotFrame(request, queryLimit, frame))
            return Mailbox::PublishResult::Invalid;
        return mailbox_.tryPublish(request.regionEpoch, request.capturedTick, std::move(frame));
    }
    // Bridge worker only. Worker must discard already-taken data after a region
    // change/disconnect and must not use this data to authorize wet audio.
    bool take(Mailbox::Frame& out) { return mailbox_.take(out); }
private:
    const BedrockBlockWorld& world_;
    Mailbox mailbox_;
};
}
