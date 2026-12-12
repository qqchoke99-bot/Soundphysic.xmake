// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "spr/VoxelShapeRay.hpp"
#include <cmath>
#include <cstdio>
#include <limits>
using namespace sprbedrock::spr;
int main() {
    const VoxelBox closed{{0,0,0}, {0.125,2,1}};
    const VoxelBox open{{0,0,0}, {1,2,0.125}};
    const Vec3 a{-1,1,0.5}, b{2,1,0.5};
    const auto hit = intersectVoxelBox(a, b, closed);
    const auto miss = intersectVoxelBox(a, b, open);
    const auto reverse = intersectVoxelBox(b, a, closed);
    const auto invalid = intersectVoxelBox(a, {std::numeric_limits<double>::quiet_NaN(), 1, 0}, closed);
    const auto degenerate = intersectVoxelBox(a, a, closed);
    const bool ok = hit.hit && std::abs(hit.fraction - 1.0 / 3.0) < 1e-6 &&
        hit.normal.x == -1 && !miss.hit && reverse.hit && reverse.normal.x == 1 &&
        !invalid.hit && !degenerate.hit;
    std::printf("voxel shape ray: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
