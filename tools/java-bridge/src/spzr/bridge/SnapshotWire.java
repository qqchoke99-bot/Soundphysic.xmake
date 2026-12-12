// SPDX-License-Identifier: GPL-3.0-only AND MIT
package spzr.bridge;

import java.io.DataInputStream;
import java.io.IOException;
import java.io.InputStream;

/** Receives one bounded SPW1 message. Does not read from a socket or launch a JVM. */
public final class SnapshotWire {
    private static final int MAGIC = 0x53505731;
    private static final int VERSION = 1;
    private static final int MAX_CELLS = 262_144;
    private static final int MAX_AXIS = 128;
    private SnapshotWire() {}

    public static WorldSnapshot read(InputStream input) throws IOException {
        DataInputStream in = new DataInputStream(input);
        if (in.readInt() != MAGIC || in.readInt() != VERSION)
            throw new IOException("unknown snapshot format");
        long epoch = in.readLong(), tick = in.readLong();
        int x = in.readInt(), y = in.readInt(), z = in.readInt();
        int sx = in.readInt(), sy = in.readInt(), sz = in.readInt();
        int count = in.readInt();
        if (epoch <= 0 || tick < 0 || sx <= 0 || sy <= 0 || sz <= 0 ||
            sx > MAX_AXIS || sy > MAX_AXIS || sz > MAX_AXIS ||
            (long) sx * sy * sz > MAX_CELLS || count != (long) sx * sy * sz)
            throw new IOException("invalid snapshot dimensions");
        byte[] cells = new byte[count];
        in.readFully(cells); // truncated data is never returned as air
        try {
            return new WorldSnapshot(epoch, tick, x, y, z, sx, sy, sz, cells);
        } catch (IllegalArgumentException e) {
            throw new IOException("invalid snapshot contents", e);
        }
    }
}
