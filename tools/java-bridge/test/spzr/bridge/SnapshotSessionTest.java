// SPDX-License-Identifier: GPL-3.0-only AND MIT
package spzr.bridge;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.util.Arrays;

/** Source-only watchdog; not run. */
public final class SnapshotSessionTest {
    private static void check(boolean b, String text) { if (!b) throw new AssertionError(text); }
    private static byte[] frame(long epoch, long tick, byte first, byte second) throws IOException {
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        DataOutputStream d = new DataOutputStream(b);
        d.writeInt(54); d.writeInt(0x53505731); d.writeInt(1);
        d.writeLong(epoch); d.writeLong(tick);
        d.writeInt(0); d.writeInt(0); d.writeInt(0);
        d.writeInt(2); d.writeInt(1); d.writeInt(1); d.writeInt(2);
        d.writeByte(first); d.writeByte(second);
        return b.toByteArray();
    }
    private static WorldSnapshot.RayStatus trace(SnapshotSession s, long tick) {
        return s.trace(tick, 2, 0.5, 0.5, 0.5, 1.5, 0.5, 0.5).status();
    }
    public static void main(String[] args) throws Exception {
        SnapshotSession s = new SnapshotSession();
        check(trace(s, 10) == WorldSnapshot.RayStatus.UNKNOWN, "missing data");
        s.beginRegion(1);
        byte[] packet = frame(1, 10, WorldSnapshot.AIR, WorldSnapshot.SOLID);
        s.receiveFrame(packet, 10, 2);
        check(trace(s, 10) == WorldSnapshot.RayStatus.HIT, "solid door");
        boolean failed = false;
        try { s.receive(new ByteArrayInputStream(Arrays.copyOf(packet, packet.length - 1)), 10, 2); }
        catch (IOException e) { failed = true; }
        check(failed && trace(s, 10) == WorldSnapshot.RayStatus.UNKNOWN, "truncation invalidates");
        s.receive(new ByteArrayInputStream(frame(1, 11, WorldSnapshot.AIR, WorldSnapshot.SOLID)), 11, 2);
        check(trace(s, 14) == WorldSnapshot.RayStatus.UNKNOWN, "expiry invalidates");
        failed = false;
        try { s.receive(new ByteArrayInputStream(packet), 11, 2); }
        catch (IOException e) { failed = true; }
        check(failed && trace(s, 11) == WorldSnapshot.RayStatus.UNKNOWN, "replay after invalidation rejected");
        byte[] trailing = Arrays.copyOf(frame(1, 12, WorldSnapshot.AIR, WorldSnapshot.SOLID), 59);
        failed = false;
        try { s.receiveFrame(trailing, 12, 2); } catch (IOException e) { failed = true; }
        check(failed && trace(s, 12) == WorldSnapshot.RayStatus.UNKNOWN, "trailing frame invalidates");
        s.beginRegion(2);
        failed = false;
        try { s.receive(new ByteArrayInputStream(packet), 10, 2); }
        catch (IOException e) { failed = true; }
        check(failed && trace(s, 10) == WorldSnapshot.RayStatus.UNKNOWN, "wrong world rejected");
        s.receive(new ByteArrayInputStream(frame(2, 11, WorldSnapshot.AIR, WorldSnapshot.AIR)), 11, 2);
        check(trace(s, 11) == WorldSnapshot.RayStatus.CLEAR, "explicit air in synthetic world");
        failed = false;
        try { s.receive(new ByteArrayInputStream(frame(2, 11, WorldSnapshot.AIR, WorldSnapshot.AIR)), 11, 2); }
        catch (IOException e) { failed = true; }
        check(failed && trace(s, 11) == WorldSnapshot.RayStatus.UNKNOWN, "duplicate tick invalidates");
        s.disconnect();
        check(trace(s, 11) == WorldSnapshot.RayStatus.UNKNOWN, "disconnect invalidates");
        failed = false;
        try { s.receive(new ByteArrayInputStream(frame(2, 12, WorldSnapshot.AIR, WorldSnapshot.AIR)), 12, 2); }
        catch (IOException e) { failed = true; }
        check(failed && trace(s, 12) == WorldSnapshot.RayStatus.UNKNOWN, "disconnected epoch cannot resume");
    }
}
