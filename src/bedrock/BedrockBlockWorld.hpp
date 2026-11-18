#pragma once

#include "spr/AcousticEvaluator.hpp"

#include <atomic>
#include <thread>

namespace sprbedrock::bedrock {

// Minimal Bedrock 1.26.52 adapter. It only calls the engine's solid-block
// predicate from the game thread, using a DDA traversal over a bounded ray.
// Until state/material access is added, solid blocks use SPR's configured
// default occlusion/reflectivity; unknown/unloaded cells are transparent.
class BedrockBlockWorld final : public spr::IBlockWorld {
public:
    using SolidFn = bool (*)(void* region, const std::int32_t* blockPosition);

    void bind(void* region, SolidFn solidFunction, std::thread::id gameThread,
              float defaultReflectivity) noexcept;
    void clear() noexcept;
    bool available() const noexcept;

    spr::RayHit raycast(spr::Vec3 from, spr::Vec3 to,
                        const spr::BlockPos* ignore) const noexcept override;
    float occlusion(spr::BlockPos block) const noexcept override;
    float reflectivity(spr::BlockPos block) const noexcept override;
    bool sturdyFace(spr::BlockPos block, spr::Vec3 outwardNormal) const noexcept override;
    bool water(spr::BlockPos block) const noexcept override;
    // Material-aware occlusion. Falls back to the upstream default while material
    // identity is unavailable; the value comes from spr/BlockMaterials.hpp otherwise.
    float materialOcclusion(spr::BlockPos block) const noexcept;

#if !defined(SPZR_NEWER_SUPPORT)
    using GetMaterialPosFn = const void* (*)(const void* region,
                                             const std::int32_t* blockPosition);
    // Raw uint32_t return lets the caller assert an exact boolean {0, 1} register value.
    using ContainsMaterialFn = std::uint32_t (*)(const void* region, const void* aabb,
                                                 std::uint32_t materialType);

    // Controls whether `water()` and `isEarSubmergedInWater()` may query verified
    // `BlockSource` liquid state (gated by the OG "Water Drowning Effect" toggle).
    void setWaterDrowningEnabled(bool enabled) noexcept;
    bool waterDrowningEnabled() const noexcept;
    bool waterQueryAvailable() const noexcept;
    bool waterCircuitTripped() const noexcept;

    // Game-thread precise listener head/ear submersion test (respects exact 8/9 source
    // water surface height, bubble columns, kelp/seagrass/waterlogged blocks, open-door
    // air pockets, and strictly ignores 1-block shallow puddles, rain, snow, and lava).
    bool isEarSubmergedInWater(spr::Vec3 earPos) const noexcept;

    // Host test injection hook (bypasses AArch64 ELF inspection while still enforcing
    // every single 7-byte Material invariant, circuit breaker, dry-air calibration,
    // surface-height rule, bounds check, toggle gate, and game-thread guard).
    void bindVerifiedWaterForTest(GetMaterialPosFn getMatFn,
                                  ContainsMaterialFn containsMatFn) noexcept;
#endif

private:
    bool solidAt(spr::BlockPos block) const noexcept;
    bool onGameThread() const noexcept;
#if !defined(SPZR_NEWER_SUPPORT)
    void probeRegionWaterSlots(void* region, SolidFn solidFunction) noexcept;
    bool readValidatedMaterial(spr::BlockPos block,
                               std::uint8_t (&outBytes)[7]) const noexcept;
    bool queryCalibratedContainsWater(spr::Vec3 probePos) const noexcept;
    void tripWaterCircuit(const char* why) const noexcept;
#endif

    std::atomic<void*> region_{nullptr};
    std::atomic<SolidFn> solidFunction_{nullptr};
#if !defined(SPZR_NEWER_SUPPORT)
    std::atomic<GetMaterialPosFn> getMaterialFn_{nullptr};
    std::atomic<ContainsMaterialFn> containsMaterialFn_{nullptr};
    std::atomic<bool> waterEnabled_{true};
    mutable std::atomic<bool> waterCircuitTripped_{false};
    mutable std::atomic<bool> containsMatCalibrated_{false};
    mutable std::atomic<bool> containsMatDisabled_{false};
#endif
    std::thread::id gameThread_{}; // written/read only at game-frame boundary
    float defaultReflectivity_ = 0.5f;
};

} // namespace sprbedrock::bedrock
