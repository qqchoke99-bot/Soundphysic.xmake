// SPDX-License-Identifier: GPL-3.0-only AND MIT
package spzr.bridge;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.IOException;

/** Unrun synthetic lifecycle and replay checks. */
public final class SoundEventSessionTest {
    private static byte[] control(int magic, long epoch) throws IOException {
        ByteArrayOutputStream b = new ByteArrayOutputStream(); DataOutputStream o = new DataOutputStream(b);
        o.writeInt(16); o.writeInt(magic); o.writeInt(1); o.writeLong(epoch); return b.toByteArray();
    }
    private static byte[] sound(int kind, long sequence, long token, double x) throws IOException {
        ByteArrayOutputStream b = new ByteArrayOutputStream(); DataOutputStream o = new DataOutputStream(b);
        o.writeInt(68); o.writeInt(0x53505331); o.writeInt(1); o.writeInt(kind);
        o.writeLong(1); o.writeLong(10); o.writeLong(sequence); o.writeLong(token);
        o.writeDouble(x); o.writeDouble(0); o.writeDouble(0); return b.toByteArray();
    }
    private static void check(boolean value) { if (!value) throw new AssertionError(); }
    public static void main(String[] args) throws Exception {
        SnapshotSession world = new SnapshotSession(); SoundEventSession sounds = new SoundEventSession();
        BridgeFrames.receive(new ByteArrayInputStream(control(0x53505231, 1)), world, sounds, 10, 2);
        BridgeFrames.receive(new ByteArrayInputStream(sound(1, 1, 0, 2)), world, sounds, 10, 2);
        BridgeFrames.receive(new ByteArrayInputStream(sound(2, 2, 22, 3)), world, sounds, 10, 2);
        check(sounds.listener(10, 2).x() == 2 && sounds.source(22, 10, 2).x() == 3);
        BridgeFrames.receive(new ByteArrayInputStream(sound(3, 3, 22, 0)), world, sounds, 10, 2);
        check(sounds.source(22, 10, 2) == null);
        boolean rejected = false;
        try { BridgeFrames.receive(new ByteArrayInputStream(sound(2, 2, 22, 3)), world, sounds, 10, 2); }
        catch (IOException e) { rejected = true; }
        check(rejected && sounds.listener(10, 2) == null && sounds.source(22, 10, 2) == null);
    }
}
