// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Synthetic geometry only; unrun and not live Bedrock door support.
#include "spr/SourceReflectionPaths.hpp"
#include <cmath>
using namespace sprbedrock::spr;
struct World final : IBlockWorld {
    mutable unsigned calls = 0;
    bool available = true, blockReturn = false;
    double ceiling = 2;
    bool queriesAvailable() const noexcept override { return available; }
    RayHit raycast(Vec3 a, Vec3 b, const BlockPos*) const noexcept override {
        ++calls; RayHit h{};
        if (a.y < 1 && b.y > ceiling) {
            h.hit = true; h.point = {a.x,ceiling,a.z}; h.normal = {0,-1,0};
            h.block = {0,static_cast<int>(ceiling)-1,0};
        } else if (blockReturn && a.y > ceiling - 0.1) { h.hit = true; h.point = a; }
        return h;
    }
    float occlusion(BlockPos) const noexcept override { return 1; }
    float reflectivity(BlockPos) const noexcept override { return 1; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }
};
int main() {
    World w;
    auto a = measureSourceReflections(w, {0,0,0}, {2,0,0}, 12);
    bool ok = a.earlyCount == 1 && a.lateCount == 0 && a.casts <= 12 && a.casts == w.calls;
    w.calls = 0;
    auto limited = measureSourceReflections(w, {0,0,0}, {2,0,0}, 3, 2);
    ok = ok && limited.earlyCount == 1 && limited.casts == 3 && w.calls == 3;
    w.blockReturn = true; w.calls = 0;
    auto blocked = measureSourceReflections(w, {0,0,0}, {2,0,0}, 12);
    ok = ok && blocked.earlyCount == 0 && blocked.lateCount == 0;
    w.blockReturn = false; w.ceiling = 20; w.calls = 0;
    const auto late = measureSourceReflections(w, {0,0,0}, {2,0,0}, 3, 2);
    ok = ok && late.earlyCount == 0 && late.lateCount == 1 && late.lateExcessMeters > 17.15;
    w.ceiling = 2;
    // A specular point outside the hit voxel must not be invented as a return.
    const auto outsideFace = measureSourceReflections(w, {0,0,0}, {6,0,0}, 3, 2);
    ok = ok && outsideFace.earlyCount == 0 && outsideFace.lateCount == 0;
    w.available = false; w.calls = 0;
    ok = ok && measureSourceReflections(w, {0,0,0}, {2,0,0}, 12).casts == 0 && w.calls == 0;
    return ok ? 0 : 1;
}
