// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Adversarial adapter checks. This simulates a full-voxel door; it does not
// establish that a real Bedrock door exposes state or collision geometry.
#include "bedrock/BedrockBlockWorld.hpp"
#include "bedrock/JavaSnapshotProducer.hpp"
#include "spr/WetOcclusion.hpp"
#include <cstdio>
#include <limits>
#include <thread>
#include <vector>

using namespace sprbedrock;
namespace {
struct MockRegion { bool doorClosed = true; };
bool solid(void* ptr, const std::int32_t* p) {
    const auto& region = *static_cast<MockRegion*>(ptr);
    // A solid wall with one doorway voxel at (0, 1, 0).
    return p[0] == 0 && (p[1] != 1 || p[2] != 0 || region.doorClosed);
}
int failures = 0;
void check(bool condition, const char* message) {
    if (!condition) { std::fprintf(stderr, "[geometry watchdog] FAIL: %s\n", message); ++failures; }
}
}
int main() {
    MockRegion region;
    bedrock::BedrockBlockWorld world;
    world.bind(&region, solid, std::this_thread::get_id(), 1.5f);
    const spr::Vec3 source{-2.5, 1.5, 0.5}, listener{2.5, 1.5, 0.5};
    world.beginQueryFrame();
    check(world.queriesAvailable() && world.raycast(source, listener, nullptr).hit,
          "closed simulated full-voxel door blocks direct ray");
    region.doorClosed = false;
    world.beginQueryFrame();
    check(!world.raycast(source, listener, nullptr).hit,
          "opening simulated door is observed after cache invalidation");
    check(world.raycast({-2.5, 1.5, 1.5}, {2.5, 1.5, 1.5}, nullptr).hit,
          "opening door does not remove adjacent wall");
    region.doorClosed = true;
    world.beginQueryFrame();
    check(world.raycast(source, listener, nullptr).hit,
          "closing simulated door blocks again after cache invalidation");
    spr::AcousticResult room{};
    room.sendGain = {0.8f, 0.6f, 0.4f, 0.2f};
    room.echoSendGain = 0.5f;
    const auto blocked = spr::occludeWetSends(room, 0.0f, 0.0f);
    check(blocked.sendGain[0] == 0.0f && blocked.sendGain[1] == 0.0f &&
          blocked.sendGain[2] == 0.0f && blocked.sendGain[3] == 0.0f &&
          blocked.echoSendGain == 0.0f, "zero authorization silences existing wet sends");
    spr::java_snapshot::Snapshot snapshot;
    snapshot.regionEpoch = 1; snapshot.capturedTick = 4;
    snapshot.x = -1; snapshot.y = 1; snapshot.z = 0;
    snapshot.sx = 3; snapshot.sy = 1; snapshot.sz = 1;
    world.beginQueryFrame();
    check(world.captureJavaSnapshot(snapshot, 3) && snapshot.cells.size() == 3 &&
          snapshot.cells[0] == 0 && snapshot.cells[1] == 2 && snapshot.cells[2] == 0,
          "adapter snapshot conservatively keeps empty voxels unknown");
    std::vector<std::uint8_t> frame;
    check(world.captureJavaSnapshotFrame(snapshot, 3, frame) && frame.size() == 59 &&
          frame[3] == 55 && frame[4] == 'S',
          "native adapter produces bounded framed snapshot");
    check(!world.captureJavaSnapshotFrame(snapshot, 2, frame) && frame.empty(),
          "failed framed capture clears stale output");
    bedrock::JavaSnapshotProducer producer(world);
    check(producer.beginRegion(1), "snapshot producer accepts initial epoch");
    check(producer.capture(snapshot, 3) == spr::java_snapshot::Mailbox::PublishResult::Published,
          "snapshot producer queues a Bedrock frame");
    spr::java_snapshot::Mailbox::Frame queued;
    check(producer.take(queued) && queued.epoch == 1 && queued.tick == 4 && queued.bytes.size() == 59,
          "bridge worker receives captured frame metadata and bytes");
    producer.invalidate();
    check(!producer.take(queued), "invalidated producer has no pending frame");
    const auto previousCells = snapshot.cells;
    check(!world.captureJavaSnapshot(snapshot, 2) && snapshot.cells == previousCells,
          "snapshot query budget rejects oversized capture without changing output");
    world.clear();
    check(!world.queriesAvailable(), "unavailable world is not reported as available");
    check(!world.captureJavaSnapshot(snapshot, 3) && snapshot.cells == previousCells,
          "unavailable world cannot publish a fresh snapshot");
    // A raycast miss with an unavailable world is NOT proof of a clear path.
    return failures ? 1 : 0;
}
