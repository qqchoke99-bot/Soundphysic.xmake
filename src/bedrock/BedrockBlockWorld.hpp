// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include "spr/AcousticEvaluator.hpp"
#include "spr/JavaWorldSnapshotWire.hpp"
#include "spr/VoxelShapeRay.hpp"

#include <atomic>
#include <array>
#include <cstdint>
#include <thread>

namespace sprbedrock::bedrock {

// Game-thread Bedrock world adapter using a bounded DDA ray traversal. Solid queries
// remain the minimum required engine interface; a version-verified identity callback
// optionally resolves each queried voxel to a BAR table entry. Missing or unmapped IDs
// use the configured conservative fallback, and unknown non-solid cells stay transparent.
class BedrockBlockWorld final : public spr::IBlockWorld {
public:
    using SolidFn = bool (*)(void* region, const std::int32_t* blockPosition);
    // Copies a verified block identifier (for example "minecraft:stone") into out.
    // The callback must NUL-terminate on success and must not retain the buffer.
    // Keep this optional until the target Bedrock build's identity accessor is verified.
    using BlockIdentityFn = bool (*)(void* region, const std::int32_t* blockPosition,
                                     char* out, std::size_t outCapacity);

    // Optional collision geometry provider. Only bind a version-verified game
    // accessor; returning false means unknown and keeps the existing solid-cube
    // fallback. True with count=0 means explicitly verified empty shape.
    // Boxes use local voxel coordinates in [0,1], at most 8 per block.
    using ShapeFn = bool (*)(void* region, const std::int32_t* position,
                             spr::VoxelBox* boxes, std::size_t capacity, std::size_t* count);
    void setVerifiedShapeProvider(ShapeFn fn) noexcept;

    // Cheap block-type reader: writes the Block::mBlockType singleton pointer
    // for the cell (one getBlock + one audited field load, no collector). The
    // air short-circuit answers open-field cells through this before the
    // shape collector is considered; classification runs through the identity
    // callback once per distinct type and is then memoized.
    using BlockTypePtrFn = bool (*)(void* region, const std::int32_t* position,
                                    void** outType);
    void setVerifiedTypePtrProvider(BlockTypePtrFn fn) noexcept;

    void bind(void* region, SolidFn solidFunction, std::thread::id gameThread,
              float defaultReflectivity,
              BlockIdentityFn identityFunction = nullptr) noexcept;
    void clear() noexcept;
    bool available() const noexcept;
    bool queriesAvailable() const noexcept override;
    // Invalidate the game-thread-only cache once per frame, before world queries.
    void beginQueryFrame() noexcept;
    // Experimental game-thread snapshot for the Java bridge. This is NOT used by
    // the renderer. Without a verified loaded-chunk/shape API, non-solid cells
    // remain Unknown; solid hits are conservative full-voxel approximations.
    // Caller supplies a monotonically changing region epoch and capture tick.
    bool captureJavaSnapshot(spr::java_snapshot::Snapshot& out,
                             std::size_t queryLimit) const;
    // Fail closed: on capture or encoding failure the output frame is cleared.
    bool captureJavaSnapshotFrame(spr::java_snapshot::Snapshot& request,
                                  std::size_t queryLimit,
                                  std::vector<std::uint8_t>& frame) const;

    spr::RayHit raycast(spr::Vec3 from, spr::Vec3 to,
                        const spr::BlockPos* ignore) const noexcept override;
    spr::MaterialAcoustics acousticsAt(spr::BlockPos block) const noexcept override;
    spr::MaterialAcoustics acousticsAtRayHit(spr::BlockPos block, spr::Vec3 rayFrom,
                                             spr::Vec3 rayTo) const noexcept override;
    float occlusion(spr::BlockPos block) const noexcept override;
    float reflectivity(spr::BlockPos block) const noexcept override;
    bool sturdyFace(spr::BlockPos block, spr::Vec3 outwardNormal) const noexcept override;
    bool water(spr::BlockPos block) const noexcept override;
    // Material-aware occlusion. Falls back to the upstream default while material
    // identity is unavailable; the value comes from spr/BlockMaterials.hpp otherwise.
    float materialOcclusion(spr::BlockPos block) const noexcept;

    // Collision-shape box query with a direct-mapped per-frame cache in front of
    // the provider. Game-thread only (same contract as solidAt); beginQueryFrame()
    // bumps the epoch so no cached shape outlives the frame that produced it.
    // Returns false when no provider is bound, the provider rejects the cell, or
    // the caller is off the game thread - never a stale hit.
    bool fetchShapeBoxes(void* region, const std::int32_t* pos,
                         spr::VoxelBox* out, std::size_t cap,
                         std::size_t* count) const noexcept;

private:
    spr::MaterialAcoustics acousticsAtImpl(spr::BlockPos block, bool rayHit,
                                           spr::Vec3 rayFrom, spr::Vec3 rayTo) const noexcept;
    bool solidAt(spr::BlockPos block) const noexcept;
    bool onGameThread() const noexcept;
    // Classifies a BlockType singleton by its identity name, memoized per
    // type (the identity string path then runs once per type): air, flat/2d
    // decoration (user's voxel-shape audit: rails, torches, wires, carpets -
    // thinner than a step, never attenuate sound), always-full cube
    // candidate, or other. Conservative: any failure is "other" and the
    // caller uses the collector. Game-thread only.
    std::uint8_t classifyType(void* region, const std::int32_t* pos,
                              const void* type) const noexcept;

    struct SolidCacheEntry {
        spr::BlockPos position{};
        void* region = nullptr;
        SolidFn function = nullptr;
        std::uint64_t epoch = 0;
        bool solid = false;
    };
    static constexpr std::size_t kSolidCacheSize = 4096;
    mutable std::array<SolidCacheEntry, kSolidCacheSize> solidCache_{};
    std::uint64_t cacheEpoch_ = 0; // accessed exclusively by the game thread
    // Clock sampled once per beginQueryFrame(). Aging the persistent shape entries used
    // to call steady_clock::now() for every queried cell, which is thousands of extra
    // clock reads per frame during dense ray work. 0.0 means "no frame begun yet".
    double frameSec_ = 0.0; // accessed exclusively by the game thread

    struct ShapeCacheEntry {
        spr::BlockPos position{};
        void* region = nullptr;
        ShapeFn function = nullptr;
        std::uint64_t epoch = 0;
        std::uint32_t count = 0;
        std::uint8_t kind = 0; // 0 unset, 1 empty, 2 full cube, 3 partial
        double verifiedSec = 0.0; // last provider verification (empty/full only)
        spr::VoxelBox boxes[8]{};
    };
    // Empty and full-cube answers persist across frames and are re-verified with
    // the provider on this fixed interval instead of every frame (the SPP
    // empty-cell memo, adapted: there is no block-change hook here, so this
    // interval is the invalidation bound for air<->full edits). Partial shapes -
    // door, slab, fence, gate, snow layer, trapdoor, stair geometry - stay
    // frame-scoped, so open/close is observed on the very next frame and the
    // door seal can never serve a stale shape.
    static constexpr double kShapeRevalidateSec = 0.5;
    // 8192 entries as 4-way set-associative sets (2048 sets x 4 ways, ~1.9 MB
    // of zero-mapped BSS, only touched slots commit): a busy multi-source
    // frame examines 8-16k distinct cells, and the previous direct-mapped
    // layouts evicted each other inside a single pass (the 1024-slot
    // configuration stalled at a 15-24% device hit rate; 4096 direct-mapped
    // still thrashes once all sources trace together in an open field).
    // Collisions are misses, never false hits.
    static constexpr std::size_t kShapeCacheWays = 4;
    static constexpr std::size_t kShapeCacheSets = 2048;
    static constexpr std::size_t kShapeCacheSize = kShapeCacheSets * kShapeCacheWays;
    mutable std::array<ShapeCacheEntry, kShapeCacheSize> shapeCache_{};
    // Per-set round-robin victim selector (game thread only, same contract as
    // cacheEpoch_).
    mutable std::array<std::uint8_t, kShapeCacheSets> shapeClock_{};
    std::atomic<void*> region_{nullptr};
    std::atomic<SolidFn> solidFunction_{nullptr};
    std::atomic<BlockIdentityFn> identityFunction_{nullptr};
    std::atomic<ShapeFn> shapeFunction_{nullptr};
    std::atomic<BlockTypePtrFn> typePtrFunction_{nullptr};
    // Air-classification memo for the type short-circuit: BlockType singleton
    // -> kind. Game-thread only (same contract as the shape cache); cleared
    // with the binding.
    struct TypeKindEntry {
        const void* type = nullptr;
        // 0 unknown, 1 air, 2 other, 3 flat/2d (treated as non-blocking),
        // 4 full-cube candidate (memo only after the collector confirms).
        std::uint8_t kind = 0;
    };
    // 1024 slots (16 KB): a modded world easily carries hundreds of BlockType
    // singletons, and a direct-mapped collision costs a full identity-function
    // round trip for every cell of the evicted type. Bigger table, same O(1)
    // lookup, cleared only when the binding changes.
    static constexpr std::size_t kTypeKindCacheSize = 1024;
    mutable std::array<TypeKindEntry, kTypeKindCacheSize> typeKinds_{};
    // Phase B type-level shape-empty memo: once the collector has verified
    // that a BlockType's collision shape is empty at some position, every
    // other cell of the same type is empty too. Grass, ferns and canopy
    // leaves are the open field's dominant non-air cells and each cell used
    // to pay a full collector round-trip per revalidation window. Keyed by
    // the type singleton ONLY: partial and full answers stay position-keyed
    // because their boxes can depend on block state (slab top/bottom, stair
    // facing, double slab), and an empty answer for one state of a type is
    // the only cross-position sharing that stays inside the existing
    // staleness contract - bounded by kShapeRevalidateSec, the identical
    // invalidation window a per-position empty entry already had (a state
    // that grows into a collision, e.g. bamboo stage, is corrected within
    // the same bound as before). Game-thread only; cleared with the binding.
    struct TypeShapeEntry {
        const void* type = nullptr;
        void* region = nullptr;
        ShapeFn function = nullptr;
        double verifiedSec = 0.0; // empty only; full is a name truth
        std::uint8_t shapeKind = 0; // 1 empty, 2 full cube
    };
    // 1024 slots (40 KB) for the same reason: one collision here re-runs the
    // shape collector for a whole type.
    static constexpr std::size_t kTypeShapeCacheSize = 1024;
    mutable std::array<TypeShapeEntry, kTypeShapeCacheSize> typeShape_{};
    // Per-BlockType material memo. Resolving a ray hit's acoustic profile used to cost a
    // native block-identity call plus a string normalize + table match on EVERY hit -
    // thousands per frame across the source and room ray budgets. A BlockType maps 1:1 to
    // a block identifier, so the profile is a property of the type, exactly like the shape
    // and kind memos above. Doors are recorded as "door" and never as a profile: their
    // result depends on the struck face (the sealed-panel test), which is per position.
    struct TypeMaterialEntry {
        const void* type = nullptr;
        // The identity provider the entry was resolved through. A provider swap can
        // answer a different identifier for the same type, so the entry only serves
        // hits resolved through the same function - one pointer compare, no clearing
        // on the per-frame bind path.
        const void* identity = nullptr;
        std::uint8_t kind = 0; // 0 empty, 1 resolved table profile, 2 door
        spr::MaterialAcoustics profile{};
    };
    static constexpr std::size_t kTypeMaterialCacheSize = 1024;
    mutable std::array<TypeMaterialEntry, kTypeMaterialCacheSize> typeMaterials_{};
    std::atomic<std::thread::id> gameThread_{};
    std::atomic<float> defaultReflectivity_{0.5f};
};

} // namespace sprbedrock::bedrock
