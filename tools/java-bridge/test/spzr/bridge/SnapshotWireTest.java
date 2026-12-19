// SPDX-License-Identifier: GPL-3.0-only AND MIT
package spzr.bridge;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.util.Arrays;

/** Unrun source-only protocol regression; fixture mirrors native wire test. */
public final class SnapshotWireTest {
    private static void check(boolean value, String msg) {
        if (!value) throw new AssertionError(msg);
    }
    private static byte[] fixture(int count) throws IOException {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        DataOutputStream out = new DataOutputStream(bytes);
        out.writeInt(0x53505731); out.writeInt(1); out.writeLong(1); out.writeLong(10);
        out.writeInt(-2); out.writeInt(1); out.writeInt(0);
        out.writeInt(2); out.writeInt(1); out.writeInt(1); out.writeInt(count);
        out.writeByte(1); out.writeByte(2);
        return bytes.toByteArray();
    }
    public static void main(String[] args) throws Exception {
        byte[] bytes = fixture(2);
        WorldSnapshot snapshot = SnapshotWire.read(new ByteArrayInputStream(bytes));
        check(snapshot.regionEpoch() == 1 && snapshot.capturedTick() == 10 &&
              snapshot.cellAt(-2, 1, 0) == WorldSnapshot.AIR &&
              snapshot.cellAt(-1, 1, 0) == WorldSnapshot.SOLID, "decode native fixture");
        boolean rejected = false;
        try { SnapshotWire.read(new ByteArrayInputStream(Arrays.copyOf(bytes, bytes.length - 1))); }
        catch (IOException e) { rejected = true; }
        check(rejected, "truncated input rejected");
        rejected = false;
        try { SnapshotWire.read(new ByteArrayInputStream(fixture(Integer.MAX_VALUE))); }
        catch (IOException e) { rejected = true; }
        check(rejected, "oversized declared count rejected");
        bytes[52] = 9; rejected = false;
        try { SnapshotWire.read(new ByteArrayInputStream(bytes)); }
        catch (IOException e) { rejected = true; }
        check(rejected, "invalid voxel state rejected");
    }
}
