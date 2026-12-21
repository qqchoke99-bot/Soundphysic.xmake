#pragma once

#include "spr/AcousticEvaluator.hpp"
#include <cstdint>

namespace sprbedrock::spr {

// A per-measurement guard on actual world.raycast calls, not estimated ray paths.
// A denied cast must never be interpreted as a real miss: callers discard the
// affected measurement if exhausted() is true.
class RoomRayBudget final : public IBlockWorld {
public:
    // Perf cut: 400 -> 360 casts per room measurement. Device-measured
    // necessity: at 280 every real-world measurement died at the evaluator
    // stage (probes + dense-geometry retries + SPP + evaluator need
    // ~300-340), so reverb and echo never published (logcat:
    // "room withdraw: eval-exhausted casts=280" at every adaptive level).
    // 360 completes the worst case with headroom while staying 10% under
    // the old 400; the user-visible ray cuts (68/68 counts, 200 source
    // ceiling) are unaffected by this safety cap.
    static constexpr std::uint32_t kLimit = 360;
    explicit RoomRayBudget(const IBlockWorld& world) noexcept : world_(world) {}
    bool queriesAvailable() const noexcept override { return world_.queriesAvailable(); }
    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        if (casts_ >= kLimit) {
            exhausted_ = true;
            RayHit unavailable{};
            unavailable.point = to;
            return unavailable;
        }
        ++casts_;
        return world_.raycast(from, to, ignore);
    }
    MaterialAcoustics acousticsAt(BlockPos p) const noexcept override { return world_.acousticsAt(p); }
    MaterialAcoustics acousticsAtRayHit(BlockPos p, Vec3 from, Vec3 to) const noexcept override {
        return world_.acousticsAtRayHit(p, from, to);
    }
    float occlusion(BlockPos p) const noexcept override { return world_.occlusion(p); }
    float reflectivity(BlockPos p) const noexcept override { return world_.reflectivity(p); }
    bool sturdyFace(BlockPos p, Vec3 normal) const noexcept override { return world_.sturdyFace(p, normal); }
    bool water(BlockPos p) const noexcept override { return world_.water(p); }
    std::uint32_t casts() const noexcept { return casts_; }
    std::uint32_t remaining() const noexcept { return kLimit - casts_; }
    bool exhausted() const noexcept { return exhausted_; }
private:
    const IBlockWorld& world_;
    mutable std::uint32_t casts_ = 0;
    mutable bool exhausted_ = false;
};

} // namespace sprbedrock::spr
