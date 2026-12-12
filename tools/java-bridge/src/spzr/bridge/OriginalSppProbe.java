// SPDX-License-Identifier: GPL-3.0-only AND MIT
package spzr.bridge;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.PrintWriter;
import java.lang.reflect.Field;
import java.lang.reflect.Modifier;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;

/**
 * Offline proof-of-concept for inspecting a user-supplied original SPP JAR.
 * This is NOT a Forge loader, Minecraft compatibility layer, or audio renderer.
 * The JAR is executable code and must be trusted; a class loader is not a sandbox.
 * No Bedrock or OpenAL access is performed here.
 */
public final class OriginalSppProbe {
    private static final String CONSTANTS =
        "com.redsmods.sound_physics_perfected.ReverbHelpers.ReverbConstants";
    private static final String MODES =
        "com.redsmods.sound_physics_perfected.ReverbHelpers.LegacyReverb";
    private static final int MAX_LINE = 64;

    private OriginalSppProbe() {}

    // Do not allocate arbitrarily long input lines from a future IPC client.
    private static String readCommand(BufferedReader in) throws java.io.IOException {
        StringBuilder result = new StringBuilder();
        boolean overflow = false;
        int ch;
        while ((ch = in.read()) != -1 && ch != '\n') {
            if (ch == '\r') continue;
            if (result.length() < MAX_LINE) result.append((char) ch);
            else overflow = true;
        }
        if (ch == -1 && result.length() == 0 && !overflow) return null;
        return overflow ? "" : result.toString();
    }

    private static void printConstants(ClassLoader loader, PrintWriter out) throws ReflectiveOperationException {
        // Only these two named fields from the original SPP class are read.
        // Initialization runs code in the supplied JAR: use only trusted files.
        Class<?> c = Class.forName(CONSTANTS, true, loader);
        Field min = c.getField("MIN_ECHO_TIME");
        Field max = c.getField("MAX_ECHO_TIME");
        if (min.getType() != float.class || max.getType() != float.class ||
            !Modifier.isStatic(min.getModifiers()) || !Modifier.isStatic(max.getModifiers())) {
            throw new ReflectiveOperationException("unexpected field types");
        }
        float a = min.getFloat(null), b = max.getFloat(null);
        if (!Float.isFinite(a) || !Float.isFinite(b) || a < 0 || b < a) {
            throw new ReflectiveOperationException("invalid bounds");
        }
        out.println("OK ECHO_BOUNDS " + a + " " + b);
    }

    private static void printModes(ClassLoader loader, PrintWriter out) throws ReflectiveOperationException {
        Class<?> c = Class.forName(MODES, true, loader);
        if (!c.isEnum()) throw new ReflectiveOperationException("not an enum");
        Object[] modes = c.getEnumConstants();
        if (modes == null || modes.length > 32) throw new ReflectiveOperationException("invalid enum");
        StringBuilder line = new StringBuilder("OK MODES");
        for (Object mode : modes) line.append(' ').append(((Enum<?>) mode).name());
        out.println(line);
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            System.err.println("Usage: OriginalSppProbe <trusted-original-spp.jar>");
            System.exit(2);
        }
        Path jar = Path.of(args[0]).toAbsolutePath().normalize();
        if (!Files.isRegularFile(jar)) {
            System.err.println("SPP JAR is not a readable file");
            System.exit(2);
        }
        URL[] urls = {jar.toUri().toURL()};
        try (URLClassLoader loader = new URLClassLoader(urls, ClassLoader.getPlatformClassLoader());
             BufferedReader in = new BufferedReader(new InputStreamReader(System.in, StandardCharsets.UTF_8));
             PrintWriter out = new PrintWriter(System.out, true, StandardCharsets.UTF_8)) {
            String command;
            while ((command = readCommand(in)) != null) {
                try {
                    switch (command) {
                        case "PING" -> out.println("OK PONG");
                        case "ECHO_BOUNDS" -> printConstants(loader, out);
                        case "MODES" -> printModes(loader, out);
                        case "QUIT" -> { out.println("OK BYE"); return; }
                        default -> out.println("ERROR UNSUPPORTED_COMMAND");
                    }
                } catch (ReflectiveOperationException | LinkageError | SecurityException e) {
                    // Fail closed; do not reveal host paths or send stack traces on the protocol.
                    out.println("ERROR SPP_CLASS_UNAVAILABLE");
                }
            }
        }
    }
}
