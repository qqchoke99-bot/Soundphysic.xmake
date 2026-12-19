// SPDX-License-Identifier: GPL-3.0-only AND MIT
package spzr.bridge;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.IOException;

/** Unrun source-only tests for lifecycle ordering. */
public final class BridgeFramesTest {
    private static byte[] control(int magic, long epoch) throws IOException {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        DataOutputStream out = new DataOutputStream(bytes);
        out.writeInt(16); out.writeInt(magic); out.writeInt(1); out.writeLong(epoch);
        return bytes.toByteArray();
    }
    private static byte[] snapshot(long epoch, long tick) throws IOException {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        DataOutputStream out = new DataOutputStream(bytes);
        out.writeInt(53); out.writeInt(0x53505731); out.writeInt(1);
        out.writeLong(epoch); out.writeLong(tick);
        out.writeInt(0); out.writeInt(0); out.writeInt(0);
        out.writeInt(1); out.writeInt(1); out.writeInt(1); out.writeInt(1); out.writeByte(2);
        return bytes.toByteArray();
    }
    private static void receive(SnapshotSession s, byte[] bytes) throws IOException {
        BridgeFrames.receive(new ByteArrayInputStream(bytes), s, 10, 2);
    }
    private static void check(boolean b) { if (!b) throw new AssertionError(); }
    public static void main(String[] args) throws Exception {
        SnapshotSession s = new SnapshotSession();
        receive(s, control(0x53505231, 1));
        receive(s, snapshot(1, 10));
        check(s.trace(10, 2, .1, .1, .1, .9, .1, .1).status() == WorldSnapshot.RayStatus.HIT);
        receive(s, control(0x53504531, 1));
        check(s.trace(10, 2, .1, .1, .1, .9, .1, .1).status() == WorldSnapshot.RayStatus.UNKNOWN);
        boolean failed = false;
        try { receive(s, snapshot(1, 10)); } catch (IOException e) { failed = true; }
        check(failed);
        receive(s, control(0x53505231, 2));
        receive(s, snapshot(2, 10));
        failed = false;
        try { receive(s, control(0x53504531, 1)); } catch (IOException e) { failed = true; }
        check(failed && s.trace(10, 2, .1, .1, .1, .9, .1, .1).status() == WorldSnapshot.RayStatus.UNKNOWN);
    }
}
