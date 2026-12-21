// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include "spr/AcousticEvaluator.hpp"
#include <algorithm>
#include <cstdint>

namespace sprbedrock::spr {

// One explicit per-update ceiling over EVERY source-related world.raycast:
// direct occlusion, legacy direction evaluation, corner paths and source
// reflections. Room measurement casts keep their separate RoomRayBudget
// (360-cast) ceiling; this budget is independent of it.
//
// The ceiling splits into a primary partition (direct occlusion + direction
// evaluation) and an auxiliary reserve (corner paths + source reflections),
// so a busy occlusion pass cannot starve opening and reflection searches
// entirely. The partitions are explicit and do not lend to each other: the
// sum can never exceed kLimit.
//
// Callers draw an allowance, run their bounded search through
// SourceRayBudgetWorld, then observe denied(). A zero allowance or a denied
// cast means "skip this work this update" — it is never evidence of a clear
// path or a blocked path.
class SourceRayBudget final {
public:
    // Unified ceiling for a single FmodSourceOcclusion::update pass across
    // all active sources. User-directed perf cut: 448 -> 200.
    static constexpr std::uint32_t kLimit = 200;
    // The 26.62 game-thread shape collector is substantially more expensive than
    // the solid-only query. Use this lower ceiling while precise voxel shapes are
    // active; the caller also spaces those passes farther apart.
    static constexpr std::uint32_t kVoxelShapeLimit = 192;
    // Auxiliary reserve shared by corner-path and source-reflection searches.
    static constexpr std::uint32_t kAuxReserve = 48;
    static constexpr std::uint32_t kPrimaryLimit = kLimit - kAuxReserve;

    explicit SourceRayBudget(std::uint32_t limit = kLimit) noexcept
        : limit_(std::clamp(limit, 1u, kLimit)),
          auxLimit_(std::min(kAuxReserve, limit_ / 4u)),
          primaryLimit_(limit_ - auxLimit_) {}

    std::uint32_t primaryAllowance() const noexcept { return primaryLimit_ - primaryUsed_; }
    std::uint32_t auxAllowance() const noexcept { return auxLimit_ - auxUsed_; }

    void commitPrimary(std::uint32_t casts) noexcept {
        primaryUsed_ = std::min(primaryLimit_, primaryUsed_ + casts);
    }
    void commitAux(std::uint32_t casts) noexcept {
        auxUsed_ = std::min(auxLimit_, auxUsed_ + casts);
    }

    std::uint32_t primaryUsed() const noexcept { return primaryUsed_; }
    std::uint32_t auxUsed() const noexcept { return auxUsed_; }
    std::uint32_t consumed() const noexcept { return primaryUsed_ + auxUsed_; }
    std::uint32_t limit() const noexcept { return limit_; }

private:
    const std::uint32_t limit_;
    const std::uint32_t auxLimit_;
    const std::uint32_t primaryLimit_;
    std::uint32_t primaryUsed_ = 0;
    std::uint32_t auxUsed_ = 0;
};

// IBlockWorld adapter that draws every raycast from a SourceRayBudget.
// Once the active partition's allowance is exhausted the wrapper denies the
// cast, records denied(), and reports queriesAvailable() == false so bounded
// searches abort fail-closed instead of reading the denial as a clear miss.
// Callers must check denied() after each search and discard the result —
// a denied measurement must never publish "no path", "clear path", or any
// gain/filter change on its own.
class SourceRayBudgetWorld final : public IBlockWorld {
public:
    enum class Phase { Primary, Aux };

    SourceRayBudgetWorld(const IBlockWorld& world, SourceRayBudget& budget) noexcept
        : world_(world), budget_(budget) {}

    // Resets the denial flag and selects which partition the next casts draw
    // from. beginPhase() must be called before the first cast of each phase.
    void beginPhase(Phase phase) noexcept {
        phase_ = phase;
        denied_ = false;
    }
    bool denied() const noexcept { return denied_; }

    bool queriesAvailable() const noexcept override {
        return !denied_ && world_.queriesAvailable();
    }

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        const std::uint32_t allowance =
            phase_ == Phase::Primary ? budget_.primaryAllowance() : budget_.auxAllowance();
        if (allowance == 0 || !world_.queriesAvailable()) {
            denied_ = true;
            RayHit denied{};
            denied.point = to;
            return denied;
        }
        if (phase_ == Phase::Primary) budget_.commitPrimary(1);
        else budget_.commitAux(1);
        return world_.raycast(from, to, ignore);
    }

    MaterialAcoustics acousticsAt(BlockPos block) const noexcept override {
        return world_.acousticsAt(block);
    }
    MaterialAcoustics acousticsAtRayHit(BlockPos block, Vec3 from, Vec3 to) const noexcept override {
        return world_.acousticsAtRayHit(block, from, to);
    }
    float occlusion(BlockPos block) const noexcept override { return world_.occlusion(block); }
    float reflectivity(BlockPos block) const noexcept override { return world_.reflectivity(block); }
    bool sturdyFace(BlockPos block, Vec3 normal) const noexcept override {
        return world_.sturdyFace(block, normal);
    }
    bool water(BlockPos block) const noexcept override { return world_.water(block); }

private:
    const IBlockWorld& world_;
    SourceRayBudget& budget_;
    Phase phase_ = Phase::Primary;
    mutable bool denied_ = false;
};

} // namespace sprbedrock::spr
