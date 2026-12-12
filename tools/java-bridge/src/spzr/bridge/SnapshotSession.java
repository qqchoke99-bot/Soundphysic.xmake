// SPDX-License-Identifier: GPL-3.0-only AND MIT
package spzr.bridge;

import java.io.ByteArrayInputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.InputStream;

/**
 * Fail-closed Java-side snapshot receiver. Not a network listener or an Android
 * service. Blocking IO must happen off both game and audio threads, with an
 * external deadline and transport authentication before any real integration.
 */
public final class SnapshotSession {
    private static final int HEADER_BYTES = 52;
    private static final int MAX_FRAME_BYTES = HEADER_BYTES + 262_144;
    private long expectedEpoch;
    private WorldSnapshot current;
    private long lastAcceptedTick = -1;
    private boolean regionActive;

    /** Invalidate the prior world before accepting a new monotonic region epoch. */
    public synchronized void beginRegion(long epoch) {
        if (epoch <= 0 || epoch <= expectedEpoch) {
            current = null;
            regionActive = false;
            throw new IllegalArgumentException("region epoch must increase");
        }
        expectedEpoch = epoch;
        regionActive = true;
        current = null;
        lastAcceptedTick = -1;
    }

    /** Ordered world-unload message. No more frames may be accepted for this epoch. */
    public synchronized void endRegion(long epoch) {
        current = null;
        if (!regionActive || expectedEpoch != epoch) {
            regionActive = false;
            throw new IllegalArgumentException("region mismatch");
        }
        regionActive = false;
    }

    /** Drop prior data on disconnect, write failure, timeout or unavailable world. */
    public synchronized void invalidate() { current = null; }

    /** A closed transport cannot resume its old region without a new epoch. */
    public synchronized void disconnect() { current = null; regionActive = false; }

    /** Entry point for a trusted same-VM JNI caller; copies must be bounded by the caller. */
    public synchronized void receiveFrame(byte[] frame, long currentTick, long maxAgeTicks) throws IOException {
        if (frame == null || frame.length < 4 + HEADER_BYTES || frame.length > 4 + MAX_FRAME_BYTES) {
            invalidate();
            throw new IOException("invalid snapshot frame");
        }
        ByteArrayInputStream input = new ByteArrayInputStream(frame);
        receive(input, currentTick, maxAgeTicks);
        if (input.available() != 0) {
            invalidate();
            throw new IOException("trailing frame data");
        }
    }

    /**
     * Caller must serialize receive operations and provide a timed, trusted stream.
     * Any invalid, old or out-of-order message clears the previous snapshot.
     */
    public void receive(InputStream source, long currentTick, long maxAgeTicks) throws IOException {
        final WorldSnapshot next;
        try {
            DataInputStream in = new DataInputStream(source);
            int length = in.readInt();
            if (length < HEADER_BYTES || length > MAX_FRAME_BYTES)
                throw new IOException("invalid snapshot frame length");
            byte[] frame = new byte[length];
            in.readFully(frame);
            ByteArrayInputStream payload = new ByteArrayInputStream(frame);
            next = SnapshotWire.read(payload);
            if (payload.available() != 0) throw new IOException("trailing snapshot data");
        } catch (IOException | RuntimeException e) {
            invalidate();
            if (e instanceof IOException) throw (IOException) e;
            throw new IOException("invalid snapshot", e);
        }
        synchronized (this) {
            if (!regionActive || expectedEpoch == 0 || !next.isCurrent(expectedEpoch, currentTick, maxAgeTicks) ||
                next.capturedTick() <= lastAcceptedTick) {
                current = null;
                throw new IOException("stale or out-of-order snapshot");
            }
            current = next;
            lastAcceptedTick = next.capturedTick();
        }
    }

    /** Missing data or a stale/changed world is always UNKNOWN. */
    public synchronized WorldSnapshot.RayResult trace(long currentTick, long maxAgeTicks,
            double ax, double ay, double az, double bx, double by, double bz) {
        if (!regionActive || current == null || !current.isCurrent(expectedEpoch, currentTick, maxAgeTicks)) {
            current = null;
            return new WorldSnapshot.RayResult(WorldSnapshot.RayStatus.UNKNOWN, 0, 0, 0, 0);
        }
        return current.trace(expectedEpoch, currentTick, maxAgeTicks, ax, ay, az, bx, by, bz);
    }
}
