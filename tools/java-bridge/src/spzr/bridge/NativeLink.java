// SPDX-License-Identifier: GPL-3.0-only AND MIT
package spzr.bridge;

/**
 * Explicit opt-in JNI round trip for a separately packaged bridge library.
 * This does not find a JVM, launch Forge, connect to Bedrock, or route audio.
 * On Android this class must first be packaged as DEX in an accessible APK or
 * class loader; a raw Java 17 .class/JAR is not an Android application package.
 */
public final class NativeLink {
    private static final int MAX_BYTES = 4096;
    private NativeLink() {}

    /** Only load a trusted, explicitly supplied absolute path. */
    public static void load(String absoluteLibraryPath) {
        if (absoluteLibraryPath == null || !new java.io.File(absoluteLibraryPath).isAbsolute())
            throw new IllegalArgumentException("absolute library path required");
        System.load(absoluteLibraryPath);
    }

    /** Copies a bounded message through C++ and returns a distinct Java array. */
    public static byte[] roundTrip(byte[] message) {
        if (message == null || message.length > MAX_BYTES)
            throw new IllegalArgumentException("invalid message length");
        return copyNative(message);
    }

    private static native byte[] copyNative(byte[] message);
}
