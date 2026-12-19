// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once
// Portable experimental segment/AABB intersection. No Bedrock collision-shape
// accessor is bound: this helper is not used by live world queries yet.
#include "spr/AcousticEvaluator.hpp"
#include <algorithm>
#include <cmath>

namespace sprbedrock::spr {
struct VoxelBox { Vec3 min{}, max{}; };
struct VoxelBoxHit { bool hit = false; double fraction = 0.0; Vec3 normal{}; };

inline VoxelBoxHit intersectVoxelBox(Vec3 from, Vec3 to, const VoxelBox& box) noexcept {
    const double f[3]{from.x, from.y, from.z};
    const double t[3]{to.x, to.y, to.z};
    const double lo[3]{box.min.x, box.min.y, box.min.z};
    const double hi[3]{box.max.x, box.max.y, box.max.z};
    double enter = 0.0, exit = 1.0;
    Vec3 normal{};
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(f[i]) || !std::isfinite(t[i]) ||
            !std::isfinite(lo[i]) || !std::isfinite(hi[i]) || lo[i] >= hi[i]) return {};
        const double d = t[i] - f[i];
        if (!std::isfinite(d)) return {};
        if (std::abs(d) < 1.0e-12) {
            if (f[i] < lo[i] || f[i] > hi[i]) return {};
            continue;
        }
        double nearT = (lo[i] - f[i]) / d;
        double farT = (hi[i] - f[i]) / d;
        const double sign = d > 0.0 ? -1.0 : 1.0;
        if (nearT > farT) std::swap(nearT, farT);
        if (nearT > enter) {
            enter = nearT;
            normal = i == 0 ? Vec3{sign, 0, 0} : i == 1 ? Vec3{0, sign, 0} : Vec3{0, 0, sign};
        }
        exit = std::min(exit, farT);
        if (enter > exit) return {};
    }
    if ((to - from).lengthSquared() <= 1.0e-24 || exit < 0.0 || enter > 1.0) return {};
    // A ray starting inside has no entry face. Leave the normal zero so a
    // future adapter must deliberately handle this case instead of guessing.
    return {true, enter, normal};
}
} // namespace sprbedrock::spr
