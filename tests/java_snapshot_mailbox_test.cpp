// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Source-only tests, not run.
#include "spr/JavaSnapshotMailbox.hpp"
#include <cstdio>
using namespace sprbedrock::spr::java_snapshot;
int main() {
    Mailbox mailbox; Mailbox::Frame result;
    Snapshot s; s.regionEpoch = 1; s.capturedTick = 1;
    s.sx = s.sy = s.sz = 1; s.cells = {0};
    std::vector<std::uint8_t> frame;
    bool ok = encodeFrame(s, frame) && mailbox.beginRegion(1);
    ok = ok && mailbox.tryPublish(1, 1, std::move(frame)) == Mailbox::PublishResult::Published;
    s.capturedTick = 2; ok = ok && encodeFrame(s, frame);
    ok = ok && mailbox.tryPublish(1, 2, std::move(frame)) == Mailbox::PublishResult::Published;
    ok = ok && mailbox.take(result) && result.epoch == 1 && result.tick == 2;
    ok = ok && !mailbox.take(result) && encodeFrame(s, frame);
    ok = ok && mailbox.tryPublish(1, 2, std::move(frame)) == Mailbox::PublishResult::Stale;
    mailbox.invalidate();
    s.capturedTick = 3;
    ok = ok && encodeFrame(s, frame) &&
        mailbox.tryPublish(1, 3, std::move(frame)) == Mailbox::PublishResult::Stale;
    ok = ok && mailbox.beginRegion(2) && encodeFrame(s, frame) &&
        mailbox.tryPublish(1, 3, std::move(frame)) == Mailbox::PublishResult::Stale;
    ok = ok && encodeFrame(s, frame) &&
        mailbox.tryPublish(2, 3, std::move(frame)) == Mailbox::PublishResult::Invalid;
    ok = ok && !mailbox.beginRegion(1);
    std::printf("snapshot mailbox: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
