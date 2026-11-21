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
    bool queriesAvailable() const noexcept override;

    spr::RayHit raycast(spr::Vec3 from, spr::Vec3 to,
                        const spr::BlockPos* ignore) const noexcept override;
    spr::MaterialAcoustics acousticsAt(spr::BlockPos block) const noexcept override;
    float occlusion(spr::BlockPos block) const noexcept override;
    float reflectivity(spr::BlockPos block) const noexcept override;
    bool sturdyFace(spr::BlockPos block, spr::Vec3 outwardNormal) const noexcept override;
    bool water(spr::BlockPos block) const noexcept override;
    // Material-aware occlusion. Falls back to the upstream default while material
    // identity is unavailable; the value comes from spr/BlockMaterials.hpp otherwise.
    float materialOcclusion(spr::BlockPos block) const noexcept;

private:
    bool solidAt(spr::BlockPos block) const noexcept;
    bool onGameThread() const noexcept;

    std::atomic<void*> region_{nullptr};
    std::atomic<SolidFn> solidFunction_{nullptr};
    std::atomic<std::thread::id> gameThread_{};
    std::atomic<float> defaultReflectivity_{0.5f};
};

} // namespace sprbedrock::bedrock
