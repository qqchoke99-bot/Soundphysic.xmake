// SPDX-License-Identifier: GPL-3.0-only AND MIT
package spzr.bridge;

import java.io.ByteArrayInputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.InputStream;

/** Ordered control and snapshot frames on a trusted, authenticated stream. */
public final class BridgeFrames {
    private static final int MAX_PAYLOAD = 52 + 262_144;
    private static final int BEGIN = 0x53505231; // SPR1
    private static final int END = 0x53504531;   // SPE1
    private static final int SNAPSHOT = 0x53505731; // SPW1
    private static final int SOUND = 0x53505331; // SPS1
    private BridgeFrames() {}

    public static void receive(InputStream source, SnapshotSession session,
                               long currentTick, long maxAgeTicks) throws IOException {
        receive(source, session, null, currentTick, maxAgeTicks);
    }

    public static void receive(InputStream source, SnapshotSession session, SoundEventSession sounds,
                               long currentTick, long maxAgeTicks) throws IOException {
        try {
            DataInputStream in = new DataInputStream(source);
            int length = in.readInt();
            if (length < 16 || length > MAX_PAYLOAD) throw new IOException("invalid bridge frame length");
            byte[] payload = new byte[length];
            in.readFully(payload);
            DataInputStream frame = new DataInputStream(new ByteArrayInputStream(payload));
            int magic = frame.readInt();
            if (magic == BEGIN || magic == END) {
                if (length != 16 || frame.readInt() != 1) throw new IOException("invalid control frame");
                long epoch = frame.readLong();
                if (magic == BEGIN) {
                    session.beginRegion(epoch);
                    if (sounds != null) sounds.beginRegion(epoch);
                } else {
                    session.endRegion(epoch);
                    if (sounds != null) sounds.endRegion(epoch);
                }
            } else if (magic == SNAPSHOT) {
                byte[] wrapped = new byte[length + 4];
                wrapped[0] = (byte)(length >>> 24); wrapped[1] = (byte)(length >>> 16);
                wrapped[2] = (byte)(length >>> 8); wrapped[3] = (byte)length;
                System.arraycopy(payload, 0, wrapped, 4, length);
                session.receiveFrame(wrapped, currentTick, maxAgeTicks);
            } else if (magic == SOUND && sounds != null) {
                sounds.receive(payload, currentTick, maxAgeTicks);
            } else throw new IOException("unknown bridge frame");
        } catch (IOException | RuntimeException e) {
            session.invalidate();
            if (sounds != null) sounds.invalidate();
            if (e instanceof IOException) throw (IOException)e;
            throw new IOException("invalid bridge control or snapshot", e);
        }
    }
}
