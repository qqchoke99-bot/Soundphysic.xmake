// SPDX-License-Identifier: GPL-3.0-only AND MIT
package spzr.bridge;

import java.util.Arrays;

/**
 * Bounded immutable voxel snapshot for the future Bedrock-to-Java bridge.
 * It does not implement the Minecraft Java Level API and is not wired to Bedrock.
 * UNKNOWN is distinct from AIR: missing/stale cells can never prove visibility.
 */
public final class WorldSnapshot {
    public static final byte UNKNOWN = 0;
    public static final byte AIR = 1;
    public static final byte SOLID = 2;
    private static final int MAX_CELLS = 262_144;
    private static final int MAX_AXIS = 128;
    private static final int MAX_COORD = 30_000_000;

    public enum RayStatus { HIT, CLEAR, UNKNOWN, INVALID }
    public record RayResult(RayStatus status, int x, int y, int z, double fraction) {}

    private final long regionEpoch;
    private final long capturedTick;
    private final int x0, y0, z0, sx, sy, sz;
    private final byte[] cells;

    public WorldSnapshot(long regionEpoch, long capturedTick,
                         int x0, int y0, int z0, int sx, int sy, int sz,
                         byte[] cells) {
        if (regionEpoch <= 0 || capturedTick < 0 || sx <= 0 || sy <= 0 || sz <= 0 ||
            sx > MAX_AXIS || sy > MAX_AXIS || sz > MAX_AXIS ||
            (long) sx * sy * sz > MAX_CELLS || cells == null ||
            cells.length != (long) sx * sy * sz ||
            !validExtent(x0, sx) || !validExtent(y0, sy) || !validExtent(z0, sz)) {
            throw new IllegalArgumentException("invalid voxel snapshot");
        }
        for (byte cell : cells) {
            if (cell != UNKNOWN && cell != AIR && cell != SOLID)
                throw new IllegalArgumentException("invalid voxel state");
        }
        this.regionEpoch = regionEpoch;
        this.capturedTick = capturedTick;
        this.x0 = x0; this.y0 = y0; this.z0 = z0;
        this.sx = sx; this.sy = sy; this.sz = sz;
        this.cells = Arrays.copyOf(cells, cells.length);
    }

    private static boolean validExtent(int origin, int size) {
        return origin >= -MAX_COORD && (long) origin + size <= MAX_COORD;
    }

    public long regionEpoch() { return regionEpoch; }
    public long capturedTick() { return capturedTick; }

    // Reject a snapshot after region change, rollback, or expiry; callers must
    // regard rejection as unknown, never as a clear path.
    public boolean isCurrent(long expectedEpoch, long currentTick, long maxAgeTicks) {
        return expectedEpoch == regionEpoch && maxAgeTicks >= 0 &&
            currentTick >= capturedTick && currentTick - capturedTick <= maxAgeTicks;
    }

    public byte cellAt(int x, int y, int z) {
        long dx = (long) x - x0, dy = (long) y - y0, dz = (long) z - z0;
        if (dx < 0 || dx >= sx || dy < 0 || dy >= sy || dz < 0 || dz >= sz)
            return UNKNOWN;
        return cells[(int) ((dy * sz + dz) * sx + dx)];
    }

    /** Full-voxel DDA only, not a partial-block collision-shape raycast. */
    public RayResult trace(long expectedEpoch, long currentTick, long maxAgeTicks,
                           double ax, double ay, double az,
                           double bx, double by, double bz) {
        if (!isCurrent(expectedEpoch, currentTick, maxAgeTicks))
            return new RayResult(RayStatus.UNKNOWN, 0, 0, 0, 0);
        if (!validPosition(ax) || !validPosition(ay) || !validPosition(az) ||
            !validPosition(bx) || !validPosition(by) || !validPosition(bz))
            return new RayResult(RayStatus.INVALID, 0, 0, 0, 0);
        double dx = bx - ax, dy = by - ay, dz = bz - az;
        if (dx * dx + dy * dy + dz * dz <= 1e-24)
            return new RayResult(RayStatus.INVALID, 0, 0, 0, 0);
        int x = (int) Math.floor(ax), y = (int) Math.floor(ay), z = (int) Math.floor(az);
        int ix = sign(dx), iy = sign(dy), iz = sign(dz);
        double tx = firstBoundary(ax, dx, ix), ty = firstBoundary(ay, dy, iy), tz = firstBoundary(az, dz, iz);
        double dtx = ix == 0 ? Double.POSITIVE_INFINITY : Math.abs(1.0 / dx);
        double dty = iy == 0 ? Double.POSITIVE_INFINITY : Math.abs(1.0 / dy);
        double dtz = iz == 0 ? Double.POSITIVE_INFINITY : Math.abs(1.0 / dz);
        double fraction = 0.0;
        // A segment entirely inside the snapshot crosses at most sx+sy+sz planes.
        int limit = sx + sy + sz + 3;
        for (int i = 0; i < limit && fraction <= 1.0; ++i) {
            byte cell = cellAt(x, y, z);
            if (cell == UNKNOWN) return new RayResult(RayStatus.UNKNOWN, x, y, z, fraction);
            if (cell == SOLID) return new RayResult(RayStatus.HIT, x, y, z, fraction);
            // At an exact edge/corner inspect all neighbouring cells touched by
            // the ray before advancing diagonally (supercover), conservatively.
            double next = Math.min(tx, Math.min(ty, tz));
            if (next > 1.0) return new RayResult(RayStatus.CLEAR, 0, 0, 0, 1.0);
            boolean crossX = tx == next, crossY = ty == next, crossZ = tz == next;
            if ((crossX && crossY) || (crossX && crossZ) || (crossY && crossZ)) {
                for (int mask = 1; mask < 8; ++mask) {
                    if (((mask & 1) != 0 && !crossX) || ((mask & 2) != 0 && !crossY) ||
                        ((mask & 4) != 0 && !crossZ)) continue;
                    int nx = x + (((mask & 1) != 0) ? ix : 0);
                    int ny = y + (((mask & 2) != 0) ? iy : 0);
                    int nz = z + (((mask & 4) != 0) ? iz : 0);
                    byte c = cellAt(nx, ny, nz);
                    if (c == UNKNOWN) return new RayResult(RayStatus.UNKNOWN, nx, ny, nz, next);
                    if (c == SOLID) return new RayResult(RayStatus.HIT, nx, ny, nz, next);
                }
            }
            if (crossX) { x += ix; tx += dtx; }
            if (crossY) { y += iy; ty += dty; }
            if (crossZ) { z += iz; tz += dtz; }
            fraction = next;
        }
        return new RayResult(RayStatus.UNKNOWN, x, y, z, fraction);
    }

    private static int sign(double v) { return v > 0.0 ? 1 : v < 0.0 ? -1 : 0; }
    private static boolean validPosition(double v) {
        return Double.isFinite(v) && v >= -MAX_COORD && v < MAX_COORD;
    }
    private static double firstBoundary(double position, double delta, int step) {
        if (step == 0) return Double.POSITIVE_INFINITY;
        double boundary = step > 0 ? Math.floor(position) + 1.0 : Math.floor(position);
        return (boundary - position) / delta;
    }
}
