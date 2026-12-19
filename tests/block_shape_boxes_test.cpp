// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Host test for the world-space shape-box clip used by the 1.26.62 collision
// shape provider. Pure math: no game binary, no ABI claims.
#include "spr/BlockShapeBoxes.hpp"

#include <cstdio>
#include <cstring>

namespace {
int failures = 0;
void check(bool ok, const char* name) {
    if (!ok) {
        ++failures;
        std::printf("FAIL %s\n", name);
    }
}
bool nearEq(double a, double b) { return a - b < 1e-6 && b - a < 1e-6; }

void record(float* dst, float minx, float miny, float minz,
            float maxx, float maxy, float maxz) {
    dst[0] = minx; dst[1] = miny; dst[2] = minz;
    dst[3] = maxx; dst[4] = maxy; dst[5] = maxz;
}
} // namespace

int main() {
    using sprbedrock::spr::VoxelBox;
    using sprbedrock::spr::clipWorldShapeBoxes;
    const double origin[3] = {5.0, 10.0, 7.0};
    VoxelBox out[8]{};
    std::size_t count = 99;

    // Full cube exactly filling the voxel → local [0,1]^3.
    float full[6];
    record(full, 5.f, 10.f, 7.f, 6.f, 11.f, 8.f);
    check(clipWorldShapeBoxes(full, 1, origin, out, 8, &count) && count == 1 &&
              nearEq(out[0].min.x, 0.0) && nearEq(out[0].max.x, 1.0) &&
              nearEq(out[0].min.y, 0.0) && nearEq(out[0].max.y, 1.0) &&
              nearEq(out[0].min.z, 0.0) && nearEq(out[0].max.z, 1.0),
          "full cube");

    // Open-door leaf: thin slab on the +x edge → local x in [0.875,1].
    float slab[6];
    record(slab, 5.875f, 10.f, 7.f, 6.f, 11.f, 8.f);
    check(clipWorldShapeBoxes(slab, 1, origin, out, 8, &count) && count == 1 &&
              nearEq(out[0].min.x, 0.875) && nearEq(out[0].max.x, 1.0),
          "edge slab");

    // Neighbour block's box (starts at x=6) does not overlap → verified empty.
    float neighbour[6];
    record(neighbour, 6.f, 10.f, 7.f, 7.f, 11.f, 8.f);
    check(clipWorldShapeBoxes(neighbour, 1, origin, out, 8, &count) && count == 0,
          "neighbour dropped");

    // Cross-boundary box is clipped to the voxel, not rejected.
    float straddle[6];
    record(straddle, 4.5f, 10.f, 7.f, 5.5f, 11.f, 8.f);
    check(clipWorldShapeBoxes(straddle, 1, origin, out, 8, &count) && count == 1 &&
              nearEq(out[0].min.x, 0.0) && nearEq(out[0].max.x, 0.5),
          "boundary clip");

    // Zero boxes: success with a verified empty result.
    check(clipWorldShapeBoxes(nullptr, 0, origin, out, 8, &count) && count == 0,
          "verified empty");

    // Non-finite geometry fails the whole query (unknown → fallback).
    float bad[6];
    record(bad, 5.f, 10.f, 7.f, 6.f, 11.f, 8.f);
    bad[4] = __builtin_nanf("");
    check(!clipWorldShapeBoxes(bad, 1, origin, out, 8, &count) && count == 0,
          "non-finite rejected");

    // Inverted box is corrupt, not empty.
    float inverted[6];
    record(inverted, 6.f, 10.f, 7.f, 5.f, 11.f, 8.f);
    check(!clipWorldShapeBoxes(inverted, 1, origin, out, 8, &count) && count == 0,
          "inverted rejected");

    // More overlapping boxes than capacity → fail instead of truncating.
    float two[12];
    record(two + 0, 5.f, 10.f, 7.f, 6.f, 11.f, 8.f);
    record(two + 6, 5.25f, 10.f, 7.f, 5.75f, 11.f, 8.f);
    check(!clipWorldShapeBoxes(two, 2, origin, out, 1, &count) && count == 0,
          "capacity overflow rejected");
    check(clipWorldShapeBoxes(two, 2, origin, out, 8, &count) && count == 2,
          "two overlaps kept");

    if (failures == 0) std::printf("block_shape_boxes_test: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
