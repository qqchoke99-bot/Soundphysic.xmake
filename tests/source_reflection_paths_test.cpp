// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Synthetic geometry only; unrun and not live Bedrock door support.
#include "spr/SourceReflectionPaths.hpp"
#include <cmath>
using namespace sprbedrock::spr;
struct World final : IBlockWorld {
    mutable unsigned calls = 0;
    bool available = true, blockReturn = false;
    bool queriesAvailable() const noexcept override { return available; }
    RayHit raycast(Vec3 a, Vec3 b, const BlockPos*) const noexcept override {
        ++calls; RayHit h{};
        if (a.y < 1 && b.y > 2) { h.hit = true; h.point = {a.x,2,a.z}; h.normal = {0,-1,0}; }
        else if (blockReturn && a.y > 1.9) { h.hit = true; h.point = a; }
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
    w.blockReturn = true; w.calls = 0;
    auto blocked = measureSourceReflections(w, {0,0,0}, {2,0,0}, 12);
    ok = ok && blocked.earlyCount == 0 && blocked.lateCount == 0;
    w.available = false; w.calls = 0;
    ok = ok && measureSourceReflections(w, {0,0,0}, {2,0,0}, 12).casts == 0 && w.calls == 0;
    return ok ? 0 : 1;
}
