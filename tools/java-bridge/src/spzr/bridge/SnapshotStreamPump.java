// SPDX-License-Identifier: GPL-3.0-only AND MIT
package spzr.bridge;

import java.io.IOException;
import java.net.Socket;
import java.util.Objects;
import java.util.function.LongSupplier;

/**
 * Worker-thread reader for an already authenticated, exclusively owned socket.
 * This does not open/listen on a socket, authenticate peers, launch a JVM, or
 * provide a cross-app interface. Closing the socket terminates the worker.
 */
public final class SnapshotStreamPump {
    private final Socket socket;
    private final SnapshotSession session;
    private final SoundEventSession sounds;
    private final LongSupplier currentTick;
    private final long maxAgeTicks;
    private final int timeoutMillis;

    public SnapshotStreamPump(Socket socket, SnapshotSession session, LongSupplier currentTick,
                              long maxAgeTicks, int timeoutMillis) {
        this(socket, session, null, currentTick, maxAgeTicks, timeoutMillis);
    }

    public SnapshotStreamPump(Socket socket, SnapshotSession session, SoundEventSession sounds,
                              LongSupplier currentTick, long maxAgeTicks, int timeoutMillis) {
        this.socket = Objects.requireNonNull(socket);
        this.session = Objects.requireNonNull(session);
        this.sounds = sounds;
        this.currentTick = Objects.requireNonNull(currentTick);
        if (maxAgeTicks < 0 || timeoutMillis <= 0 || timeoutMillis > 30000)
            throw new IllegalArgumentException("invalid timeout or age");
        this.maxAgeTicks = maxAgeTicks;
        this.timeoutMillis = timeoutMillis;
    }

    /**
     * Run off game/audio threads; the sender must send an ordered begin-region frame. A disconnect,
     * timeout, malformed frame or callback failure invalidates world data and
     * closes the socket. Socket read timeout bounds individual blocked reads,
     * not the total time for a malicious peer trickling a frame; an external
     * absolute-deadline/watchdog and peer authentication are still mandatory.
     */
    public void run() throws IOException {
        try (Socket owned = socket) {
            owned.setSoTimeout(timeoutMillis);
            while (!owned.isClosed()) {
                BridgeFrames.receive(owned.getInputStream(), session, sounds, currentTick.getAsLong(), maxAgeTicks);
            }
        } finally {
            session.disconnect();
            if (sounds != null) sounds.invalidate();
        }
    }
}
