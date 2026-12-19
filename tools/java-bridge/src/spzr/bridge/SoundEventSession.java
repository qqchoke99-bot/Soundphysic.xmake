// SPDX-License-Identifier: GPL-3.0-only AND MIT
package spzr.bridge;

import java.io.ByteArrayInputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.util.HashMap;
import java.util.Map;

/**
 * Bounded event state for an eventual Java mod adapter. Never authorizes audio.
 * Source tokens are opaque bridge identities, not OpenAL or FMOD IDs.
 */
public final class SoundEventSession {
    private static final int MAX_SOURCES = 48;
    private long epoch, lastSequence, lastTick;
    private boolean active;
    private Pose listener;
    private final Map<Long, Pose> sources = new HashMap<>();
    public record Pose(double x, double y, double z, long tick) {}

    public synchronized void beginRegion(long next) {
        clear();
        if (next <= epoch || next <= 0) { active = false; throw new IllegalArgumentException("epoch"); }
        epoch = next; lastSequence = 0; lastTick = 0; active = true;
    }
    public synchronized void endRegion(long expected) {
        clear();
        if (!active || epoch != expected) { active = false; throw new IllegalArgumentException("epoch"); }
        active = false;
    }
    public synchronized void invalidate() { active = false; clear(); }
    private void clear() { listener = null; sources.clear(); }
    private static boolean coordinate(double v) { return Double.isFinite(v) && Math.abs(v) < 30_000_000; }
    private static boolean current(Pose p, long now, long age) {
        return p != null && age >= 0 && now >= p.tick && now - p.tick <= age;
    }
    public synchronized Pose listener(long now, long maxAge) {
        return active && current(listener, now, maxAge) ? listener : null;
    }
    public synchronized Pose source(long token, long now, long maxAge) {
        Pose p = sources.get(token);
        return active && current(p, now, maxAge) ? p : null;
    }
    /** Consumes one bounded payload after stream authentication and frame decoding. */
    public synchronized void receive(byte[] payload, long now, long maxAge) throws IOException {
        try {
            if (payload == null || payload.length != 68) throw new IOException("sound event length");
            DataInputStream in = new DataInputStream(new ByteArrayInputStream(payload));
            if (in.readInt() != 0x53505331 || in.readInt() != 1) throw new IOException("sound event format");
            int kind = in.readInt();
            long messageEpoch = in.readLong(), tick = in.readLong(), seq = in.readLong(), token = in.readLong();
            double x = in.readDouble(), y = in.readDouble(), z = in.readDouble();
            if (!active || messageEpoch != epoch || seq <= lastSequence || tick < lastTick ||
                now < tick || maxAge < 0 || now - tick > maxAge || token < 0 ||
                !coordinate(x) || !coordinate(y) || !coordinate(z) ||
                kind < 1 || kind > 3 || ((kind == 1) != (token == 0)) ||
                (kind == 3 && (x != 0 || y != 0 || z != 0)))
                throw new IOException("invalid or stale sound event");
            if (kind == 2 && !sources.containsKey(token) && sources.size() >= MAX_SOURCES)
                throw new IOException("source capacity exceeded");
            lastSequence = seq;
            lastTick = tick;
            if (kind == 1) listener = new Pose(x, y, z, tick);
            else if (kind == 2) sources.put(token, new Pose(x, y, z, tick));
            else sources.remove(token);
        } catch (IOException | RuntimeException e) {
            invalidate();
            if (e instanceof IOException) throw (IOException)e;
            throw new IOException("invalid sound event", e);
        }
    }
}
