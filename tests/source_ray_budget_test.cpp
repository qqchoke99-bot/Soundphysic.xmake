// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Host test for the unified per-update source-ray ceiling: partitions,
// commit clamping, and SourceRayBudgetWorld's fail-closed denial semantics.
#include "spr/SourceRayBudget.hpp"

#include <cstdio>

using namespace sprbedrock::spr;

namespace {
struct CountingWorld final : IBlockWorld {
    mutable std::uint32_t casts = 0;
    bool queriesAvailable() const noexcept override { return true; }
    RayHit raycast(Vec3, Vec3 to, const BlockPos*) const noexcept override {
        ++casts;
        RayHit miss{};
        miss.point = to;
        return miss;
    }
    MaterialAcoustics acousticsAt(BlockPos) const noexcept override { return {}; }
    MaterialAcoustics acousticsAtRayHit(BlockPos, Vec3, Vec3) const noexcept override {
        return {};
    }
    float occlusion(BlockPos) const noexcept override { return 0.25f; }
    float reflectivity(BlockPos) const noexcept override { return 0.75f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }
};
} // namespace

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); ++failures; }
    };

    // Partition contract: one explicit ceiling, two explicit reserves.
    check(SourceRayBudget::kLimit == 200, "unified ceiling is 200");
    check(SourceRayBudget::kAuxReserve == 48, "aux reserve stays 48");
    check(SourceRayBudget::kPrimaryLimit == SourceRayBudget::kLimit -
              SourceRayBudget::kAuxReserve, "primary + aux == limit");

    SourceRayBudget budget;
    check(budget.primaryAllowance() == SourceRayBudget::kPrimaryLimit,
          "fresh primary allowance");
    check(budget.auxAllowance() == SourceRayBudget::kAuxReserve, "fresh aux allowance");
    check(budget.consumed() == 0, "fresh budget consumes nothing");

    budget.commitPrimary(100);
    check(budget.primaryUsed() == 100 && budget.auxUsed() == 0,
          "primary commit does not touch aux");
    budget.commitAux(6);
    check(budget.auxUsed() == 6 && budget.primaryUsed() == 100,
          "aux commit does not touch primary");
    check(budget.consumed() == 106, "consumed sums both partitions");

    // Commits clamp at the partition limits; the ceiling cannot be exceeded.
    budget.commitPrimary(100000);
    budget.commitAux(100000);
    check(budget.primaryAllowance() == 0 && budget.auxAllowance() == 0,
          "clamped commits exhaust allowances");
    check(budget.consumed() == SourceRayBudget::kLimit,
          "consumed never exceeds the unified ceiling");

    // Precision collision shapes use a smaller independent ceiling while
    // preserving the same hard-deny and primary/aux partition guarantees.
    SourceRayBudget shapeBudget(SourceRayBudget::kVoxelShapeLimit);
    check(shapeBudget.limit() == SourceRayBudget::kVoxelShapeLimit,
          "precision-shape budget applies its lower pass ceiling");
    check(shapeBudget.primaryAllowance() == 144 && shapeBudget.auxAllowance() == 48,
          "precision-shape budget preserves a bounded 48-cast auxiliary reserve");
    shapeBudget.commitPrimary(100000);
    shapeBudget.commitAux(100000);
    check(shapeBudget.consumed() == SourceRayBudget::kVoxelShapeLimit &&
              shapeBudget.primaryAllowance() == 0 && shapeBudget.auxAllowance() == 0,
          "precision-shape budget cannot exceed its smaller hard ceiling");

    // Wrapper: casts draw from the active partition only.
    CountingWorld world;
    SourceRayBudget fresh; // fresh budget for wrapper checks
    SourceRayBudgetWorld wrapper(world, fresh);
    wrapper.beginPhase(SourceRayBudgetWorld::Phase::Primary);
    for (int i = 0; i < 10; ++i) (void)wrapper.raycast({}, {}, nullptr);
    check(world.casts == 10 && fresh.primaryUsed() == 10 && fresh.auxUsed() == 0,
          "primary phase draws only the primary partition");
    wrapper.beginPhase(SourceRayBudgetWorld::Phase::Aux);
    for (int i = 0; i < 5; ++i) (void)wrapper.raycast({}, {}, nullptr);
    check(world.casts == 15 && fresh.auxUsed() == 5,
          "aux phase draws only the aux partition");
    check(!wrapper.denied(), "no denial within allowances");

    // Hard denial at zero allowance: hit=false must come with denied() and
    // queriesAvailable()==false so searches abort instead of reading a clear
    // path out of the denial.
    SourceRayBudget empty;
    empty.commitPrimary(SourceRayBudget::kPrimaryLimit);
    CountingWorld world2;
    SourceRayBudgetWorld starved(world2, empty);
    starved.beginPhase(SourceRayBudgetWorld::Phase::Primary);
    const RayHit denied = starved.raycast({}, {1.0, 2.0, 3.0}, nullptr);
    check(!denied.hit && starved.denied(), "zero allowance denies the cast");
    check(denied.point.x == 1.0 && denied.point.y == 2.0 && denied.point.z == 3.0,
          "denied hit carries the requested endpoint, not a real hit point");
    check(!starved.queriesAvailable(),
          "denial makes queriesAvailable() false so callers fail closed");
    check(world2.casts == 0, "denied cast never reaches the wrapped world");

    // A fresh phase resets the denial flag, and the wrapped world's own
    // availability still propagates.
    starved.beginPhase(SourceRayBudgetWorld::Phase::Aux);
    check(!starved.denied(), "beginPhase resets the denial flag");
    check(starved.queriesAvailable(), "availability recovers after beginPhase");

    // Forwarding: acoustic lookups pass through unchanged.
    check(wrapper.occlusion({1, 2, 3}) == 0.25f &&
          wrapper.reflectivity({1, 2, 3}) == 0.75f &&
          wrapper.sturdyFace({1, 2, 3}, {}) && !wrapper.water({1, 2, 3}),
          "acoustic lookups forward to the wrapped world");

    if (failures == 0) std::printf("source_ray_budget_test: OK\n");
    return failures == 0 ? 0 : 1;
}
