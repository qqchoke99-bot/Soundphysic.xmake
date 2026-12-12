// SPDX-License-Identifier: GPL-3.0-only AND MIT
package spzr.bridge;

import java.util.Arrays;

/** Source-only regression; not built or run. */
public final class WorldSnapshotTest {
    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }
    public static void main(String[] args) {
        byte[] cells = new byte[5 * 3 * 3];
        Arrays.fill(cells, WorldSnapshot.AIR);
        WorldSnapshot open = new WorldSnapshot(1, 10, -2, 0, -1, 5, 3, 3, cells);
        check(open.trace(1, 11, 2, -1.5, 1.5, 0.5, 2.5, 1.5, 0.5).status()
              == WorldSnapshot.RayStatus.CLEAR, "clear doorway");
        cells[(1 * 3 + 1) * 5 + 2] = WorldSnapshot.SOLID;
        WorldSnapshot closed = new WorldSnapshot(1, 12, -2, 0, -1, 5, 3, 3, cells);
        check(closed.trace(1, 12, 2, -1.5, 1.5, 0.5, 2.5, 1.5, 0.5).status()
              == WorldSnapshot.RayStatus.HIT, "closed doorway");
        check(open.cellAt(0, 1, 0) == WorldSnapshot.AIR, "snapshot is immutable");
        check(closed.trace(2, 12, 2, -1.5, 1.5, 0.5, 2.5, 1.5, 0.5).status()
              == WorldSnapshot.RayStatus.UNKNOWN, "region change fails closed");
        check(closed.trace(1, 20, 2, -1.5, 1.5, 0.5, 2.5, 1.5, 0.5).status()
              == WorldSnapshot.RayStatus.UNKNOWN, "stale data fails closed");
        check(open.trace(1, 10, 1, -1.5, 1.5, 0.5, 10.5, 1.5, 0.5).status()
              == WorldSnapshot.RayStatus.UNKNOWN, "out of snapshot is not air");
        check(open.trace(1, 10, 1, Double.NaN, 1, 0, 1, 1, 0).status()
              == WorldSnapshot.RayStatus.INVALID, "invalid coordinates");
    }
}
