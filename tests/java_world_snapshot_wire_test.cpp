// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "spr/JavaWorldSnapshotWire.hpp"
#include <cstdint>
#include <cstdio>
#include <vector>
using namespace sprbedrock::spr::java_snapshot;
int main() {
    Snapshot s;
    s.regionEpoch = 1; s.capturedTick = 10;
    s.x = -2; s.y = 1; s.z = 0; s.sx = 2; s.sy = 1; s.sz = 1;
    s.cells = {static_cast<std::uint8_t>(Cell::Air), static_cast<std::uint8_t>(Cell::Solid)};
    std::vector<std::uint8_t> wire;
    bool ok = encode(s, wire) && wire.size() == 54 && wire[0] == 'S' && wire[3] == '1' &&
              wire[24] == 0xff && wire[27] == 0xfe && wire[51] == 2 && wire[52] == 1 && wire[53] == 2;
    std::vector<std::uint8_t> frame;
    ok = ok && encodeFrame(s, frame) && frame.size() == 58 &&
         frame[0] == 0 && frame[1] == 0 && frame[2] == 0 && frame[3] == 54 &&
         frame[4] == 'S' && frame[7] == '1';
    std::vector<std::uint8_t> control;
    ok = ok && encodeRegionControl(1, true, control) && control.size() == 20 &&
         control[3] == 16 && control[4] == 'S' && control[6] == 'R' && control[19] == 1;
    const auto controlBefore = control;
    ok = ok && !encodeRegionControl(0, false, control) && control == controlBefore;
    ok = ok && encodeRegionControl(1, false, control) && control[6] == 'E';
    Snapshot captured = s;
    int queries = 0;
    ok = ok && !capture(captured, 1, [&](int, int, int) { ++queries; return Cell::Air; }) && queries == 0;
    ok = ok && capture(captured, 2, [&](int x, int, int) {
        ++queries; return x == -2 ? Cell::Unknown : Cell::Solid;
    }) && queries == 2 && captured.cells[0] == 0 && captured.cells[1] == 2;
    const auto previous = wire;
    s.cells[0] = 99;
    ok = ok && !encode(s, wire) && wire == previous;
    s.cells[0] = 1; s.regionEpoch = 0;
    ok = ok && !encode(s, wire) && wire == previous;
    std::printf("Java snapshot wire: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
