// SPDX-License-Identifier: GPL-3.0-only AND MIT
package spzr.bridge;
import java.util.Arrays;
/** Requires a separately built native library; source only, not run. */
public final class NativeLinkTest {
    public static void main(String[] args) {
        if (args.length != 1) throw new IllegalArgumentException("absolute library path required");
        NativeLink.load(args[0]);
        byte[] original = {0, 1, -1, 42};
        byte[] copy = NativeLink.roundTrip(original);
        if (copy == original || !Arrays.equals(original, copy)) throw new AssertionError("JNI round trip");
        if (NativeLink.roundTrip(new byte[0]).length != 0) throw new AssertionError("empty");
        boolean rejected = false;
        try { NativeLink.roundTrip(new byte[4097]); } catch (IllegalArgumentException e) { rejected = true; }
        if (!rejected) throw new AssertionError("limit");
    }
}
