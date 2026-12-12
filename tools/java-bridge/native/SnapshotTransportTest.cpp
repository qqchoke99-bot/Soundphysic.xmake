// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Source-only POSIX socketpair transport checks; not run.
#include "SnapshotTransport.hpp"
#include "spr/JavaWorldSnapshotWire.hpp"
#include <sys/socket.h>
#include <unistd.h>
#include <chrono>
#include <vector>
int main() {
    int fd[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd) != 0) return 1;
    sprbedrock::spr::java_snapshot::Snapshot s;
    s.regionEpoch = 1; s.capturedTick = 2; s.sx = s.sy = s.sz = 1; s.cells = {0};
    std::vector<std::uint8_t> frame, received(57);
    bool ok = sprbedrock::spr::java_snapshot::encodeFrame(s, frame) &&
        spzr::java_bridge::sendSnapshotFrame(fd[0], frame, std::chrono::milliseconds(100));
    std::size_t offset = 0;
    while (ok && offset < received.size()) {
        const auto n = read(fd[1], received.data() + offset, received.size() - offset);
        if (n <= 0) { ok = false; break; }
        offset += static_cast<std::size_t>(n);
    }
    ok = ok && received == frame;
    close(fd[1]);
    ok = ok && !spzr::java_bridge::sendSnapshotFrame(fd[0], frame, std::chrono::milliseconds(100));
    close(fd[0]);
    return ok ? 0 : 1;
}
