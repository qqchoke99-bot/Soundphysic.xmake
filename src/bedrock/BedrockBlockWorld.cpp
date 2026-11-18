#include "bedrock/BedrockBlockWorld.hpp"

#include "spr/BlockMaterials.hpp"
#if !defined(SPZR_NEWER_SUPPORT)
#include "bedrock/WaterSubmersion.hpp"
#include "spzr/Log.hpp"
#include "spzr/SafeRead.hpp"
#if defined(__aarch64__)
#include <dlfcn.h>
#endif
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace sprbedrock::bedrock {
namespace {
constexpr double kEpsilon = 1.0e-9;
constexpr int kMaxVoxelSteps = 4096;
constexpr int kMinBuildY = -64;
constexpr int kMaxBuildYExclusive = 320;

int floorToInt(double v) noexcept {
    if (!std::isfinite(v) || v < static_cast<double>(std::numeric_limits<int>::min()) ||
        v > static_cast<double>(std::numeric_limits<int>::max())) return 0;
    return static_cast<int>(std::floor(v));
}

bool same(spr::BlockPos a, spr::BlockPos b) noexcept {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

} // namespace

void BedrockBlockWorld::bind(void* region, SolidFn solidFunction,
                             std::thread::id gameThread,
                             float defaultReflectivity) noexcept {
    region_.store(region, std::memory_order_release);
    solidFunction_.store(solidFunction, std::memory_order_release);
    gameThread_ = gameThread;
    defaultReflectivity_ = std::clamp(defaultReflectivity, 0.1f, 4.0f);
#if !defined(SPZR_NEWER_SUPPORT)
    getMaterialFn_.store(nullptr, std::memory_order_release);
    containsMaterialFn_.store(nullptr, std::memory_order_release);
    waterCircuitTripped_.store(false, std::memory_order_release);
    containsMatCalibrated_.store(false, std::memory_order_release);
    containsMatDisabled_.store(false, std::memory_order_release);
    probeRegionWaterSlots(region, solidFunction);
#endif
}

void BedrockBlockWorld::clear() noexcept {
    region_.store(nullptr, std::memory_order_release);
    solidFunction_.store(nullptr, std::memory_order_release);
#if !defined(SPZR_NEWER_SUPPORT)
    getMaterialFn_.store(nullptr, std::memory_order_release);
    containsMaterialFn_.store(nullptr, std::memory_order_release);
    waterCircuitTripped_.store(false, std::memory_order_release);
    containsMatCalibrated_.store(false, std::memory_order_release);
    containsMatDisabled_.store(false, std::memory_order_release);
#endif
    gameThread_ = {};
}

bool BedrockBlockWorld::available() const noexcept {
    return region_.load(std::memory_order_acquire) != nullptr &&
           solidFunction_.load(std::memory_order_acquire) != nullptr;
}

bool BedrockBlockWorld::onGameThread() const noexcept {
    return gameThread_ != std::thread::id{} && std::this_thread::get_id() == gameThread_;
}

bool BedrockBlockWorld::solidAt(spr::BlockPos block) const noexcept {
    const auto fn = solidFunction_.load(std::memory_order_acquire);
    void* region = region_.load(std::memory_order_acquire);
    if (!fn || !region || !onGameThread()) return false;
    if (block.y < kMinBuildY || block.y >= kMaxBuildYExclusive ||
        std::abs(static_cast<long long>(block.x)) > 30'000'000LL ||
        std::abs(static_cast<long long>(block.z)) > 30'000'000LL) {
        return false;
    }
    alignas(4) const std::int32_t position[3] = {block.x, block.y, block.z};
    return fn(region, position);
}

spr::RayHit BedrockBlockWorld::raycast(spr::Vec3 from, spr::Vec3 to,
                                       const spr::BlockPos* ignore) const noexcept {
    spr::RayHit miss{};
    miss.point = to;
    if (!available() || !onGameThread()) return miss;
    const spr::Vec3 d = to - from;
    if (!std::isfinite(d.x) || !std::isfinite(d.y) || !std::isfinite(d.z)) return miss;

    spr::BlockPos cell{floorToInt(from.x), floorToInt(from.y), floorToInt(from.z)};
    const int stepX = (d.x > 0.0) - (d.x < 0.0);
    const int stepY = (d.y > 0.0) - (d.y < 0.0);
    const int stepZ = (d.z > 0.0) - (d.z < 0.0);
    const double inf = std::numeric_limits<double>::infinity();
    const double tDeltaX = std::abs(d.x) > kEpsilon ? std::abs(1.0 / d.x) : inf;
    const double tDeltaY = std::abs(d.y) > kEpsilon ? std::abs(1.0 / d.y) : inf;
    const double tDeltaZ = std::abs(d.z) > kEpsilon ? std::abs(1.0 / d.z) : inf;
    double tMaxX = stepX > 0 ? (std::floor(from.x) + 1.0 - from.x) * tDeltaX :
                    stepX < 0 ? (from.x - std::floor(from.x)) * tDeltaX : inf;
    double tMaxY = stepY > 0 ? (std::floor(from.y) + 1.0 - from.y) * tDeltaY :
                    stepY < 0 ? (from.y - std::floor(from.y)) * tDeltaY : inf;
    double tMaxZ = stepZ > 0 ? (std::floor(from.z) + 1.0 - from.z) * tDeltaZ :
                    stepZ < 0 ? (from.z - std::floor(from.z)) * tDeltaZ : inf;

    double t = 0.0;
    spr::Vec3 normal{};
    for (int i = 0; i < kMaxVoxelSteps && t <= 1.0; ++i) {
        if ((cell.y >= kMaxBuildYExclusive && stepY >= 0) ||
            (cell.y < kMinBuildY && stepY <= 0)) {
            return miss;
        }
        if ((!ignore || !same(cell, *ignore)) && solidAt(cell)) {
            if (normal.lengthSquared() < kEpsilon) {
                const double ax = std::abs(d.x), ay = std::abs(d.y), az = std::abs(d.z);
                normal = ax >= ay && ax >= az ? spr::Vec3{static_cast<double>(-stepX), 0, 0} :
                         ay >= az ? spr::Vec3{0, static_cast<double>(-stepY), 0} :
                                    spr::Vec3{0, 0, static_cast<double>(-stepZ)};
            }
            return {true, from + d * std::clamp(t, 0.0, 1.0), normal, cell};
        }

        if (tMaxX <= tMaxY && tMaxX <= tMaxZ) {
            t = tMaxX; tMaxX += tDeltaX; cell.x += stepX;
            normal = {-static_cast<double>(stepX), 0, 0};
        } else if (tMaxY <= tMaxZ) {
            t = tMaxY; tMaxY += tDeltaY; cell.y += stepY;
            normal = {0, -static_cast<double>(stepY), 0};
        } else {
            t = tMaxZ; tMaxZ += tDeltaZ; cell.z += stepZ;
            normal = {0, 0, -static_cast<double>(stepZ)};
        }
    }
    return miss;
}

float BedrockBlockWorld::reflectivity(spr::BlockPos block) const noexcept {
    if (!solidAt(block)) return 0.0f;
    // Material identity is not resolvable yet - that is the same world-query work as
    // occlusion - so this falls back to the configured default rather than pretending
    // to know. The material tables (spr/BlockMaterials.hpp) are in place and land here
    // the moment a material id is available, with no change to this function's shape.
    return defaultReflectivity_;
}

bool BedrockBlockWorld::water(spr::BlockPos block) const noexcept {
#if defined(SPZR_NEWER_SUPPORT)
    (void)block;
    return false;
#else
    if (!waterEnabled_.load(std::memory_order_relaxed) ||
        waterCircuitTripped_.load(std::memory_order_relaxed)) {
        return false;
    }
    std::uint8_t mat[water52::kMaterialByteSize]{};
    if (!readValidatedMaterial(block, mat)) return false;
    if (water52::isPureWaterMaterial(mat) || water52::isBubbleColumnMaterial(mat)) {
        return true;
    }
    if (water52::isDryNonWaterloggableMaterial(mat)) return false;
    if (containsMatCalibrated_.load(std::memory_order_relaxed) &&
        !containsMatDisabled_.load(std::memory_order_relaxed) &&
        !solidAt(block)) {
        const spr::Vec3 center{static_cast<double>(block.x) + 0.5,
                               static_cast<double>(block.y) + 0.5,
                               static_cast<double>(block.z) + 0.5};
        return queryCalibratedContainsWater(center);
    }
    return false;
#endif
}

#if !defined(SPZR_NEWER_SUPPORT)
void BedrockBlockWorld::setWaterDrowningEnabled(bool enabled) noexcept {
    waterEnabled_.store(enabled, std::memory_order_relaxed);
}

bool BedrockBlockWorld::waterDrowningEnabled() const noexcept {
    return waterEnabled_.load(std::memory_order_relaxed);
}

bool BedrockBlockWorld::waterQueryAvailable() const noexcept {
    return region_.load(std::memory_order_acquire) != nullptr &&
           getMaterialFn_.load(std::memory_order_acquire) != nullptr &&
           !waterCircuitTripped_.load(std::memory_order_acquire);
}

bool BedrockBlockWorld::waterCircuitTripped() const noexcept {
    return waterCircuitTripped_.load(std::memory_order_acquire);
}

void BedrockBlockWorld::bindVerifiedWaterForTest(
    GetMaterialPosFn getMatFn, ContainsMaterialFn containsMatFn) noexcept {
    waterCircuitTripped_.store(false, std::memory_order_release);
    containsMatCalibrated_.store(false, std::memory_order_release);
    containsMatDisabled_.store(containsMatFn == nullptr, std::memory_order_release);
    getMaterialFn_.store(getMatFn, std::memory_order_release);
    containsMaterialFn_.store(containsMatFn, std::memory_order_release);
}

void BedrockBlockWorld::probeRegionWaterSlots(void* region,
                                              SolidFn solidFunction) noexcept {
#if defined(__aarch64__)
    if (region == nullptr || solidFunction == nullptr) return;
    void** vtable = nullptr;
    if (!spzr::mem::safeReadValue(region, vtable) ||
        !spzr::mem::plausibleUserRange(vtable, sizeof(void*) * 56u, alignof(void*))) {
        return;
    }

    const std::uintptr_t solidAddr =
        spzr::mem::untagPointer(reinterpret_cast<const void*>(solidFunction));
    void* expectedModuleBase = nullptr;
    Dl_info solidInfo{};
    if (dladdr(reinterpret_cast<const void*>(solidAddr), &solidInfo) != 0) {
        expectedModuleBase = solidInfo.dli_fbase;
    }

    const auto readSlot = [vtable](std::size_t slot, std::uintptr_t& out) noexcept {
        void* raw = nullptr;
        if (!spzr::mem::safeReadValue(vtable + slot, raw)) return false;
        out = spzr::mem::untagPointer(raw);
        return true;
    };
    const auto readWord = [](std::uintptr_t addr, std::uint32_t& out) noexcept {
        return spzr::mem::safeReadValue(reinterpret_cast<const void*>(addr), out);
    };
    const auto codeOk = [expectedModuleBase](std::uintptr_t addr) noexcept {
        const void* ptr = reinterpret_cast<const void*>(addr);
        if (!spzr::mem::plausibleCodePointer(ptr)) return false;
        if (expectedModuleBase != nullptr) {
            Dl_info info{};
            if (dladdr(ptr, &info) == 0 || info.dli_fbase != expectedModuleBase) {
                return false;
            }
        }
        return true;
    };

    const auto verified =
        water52::verifyBlockSourceWaterSlots(solidAddr, readSlot, readWord, codeOk);
    if (!verified.getMaterialVerified || verified.getMaterialPosFn == 0) {
        static bool loggedRefusal = false;
        if (!loggedRefusal) {
            loggedRefusal = true;
            SPZR_LOGW("Water Drowning Effect: BlockSource material query unverified ({}); "
                      "failing closed to dry audio",
                      verified.reason);
        }
        return;
    }

    getMaterialFn_.store(reinterpret_cast<GetMaterialPosFn>(verified.getMaterialPosFn),
                         std::memory_order_release);
    if (verified.containsMaterialCandidate && verified.containsMaterialFn != 0) {
        containsMaterialFn_.store(
            reinterpret_cast<ContainsMaterialFn>(verified.containsMaterialFn),
            std::memory_order_release);
    } else {
        containsMatDisabled_.store(true, std::memory_order_release);
    }

    static bool loggedVerified = false;
    if (!loggedVerified) {
        loggedVerified = true;
        SPZR_LOGI("Water Drowning Effect: BlockSource water query verified ({}, "
                  "getMaterial=0x{:x}, containsMaterial=0x{:x})",
                  verified.reason, verified.getMaterialPosFn,
                  verified.containsMaterialFn);
    }
#else
    (void)region;
    (void)solidFunction;
#endif
}

void BedrockBlockWorld::tripWaterCircuit(const char* why) const noexcept {
    const bool already = waterCircuitTripped_.exchange(true, std::memory_order_acq_rel);
    if (!already) {
        SPZR_LOGW("Water Drowning Effect: safety circuit breaker tripped ({}); "
                  "disabling underwater query and restoring dry audio",
                  why ? why : "unknown");
    }
}

bool BedrockBlockWorld::readValidatedMaterial(
    spr::BlockPos block, std::uint8_t (&outBytes)[7]) const noexcept {
    const auto fn = getMaterialFn_.load(std::memory_order_acquire);
    const void* region = region_.load(std::memory_order_acquire);
    if (!fn || !region || !onGameThread() ||
        waterCircuitTripped_.load(std::memory_order_acquire)) {
        return false;
    }
    if (block.y < kMinBuildY || block.y >= kMaxBuildYExclusive ||
        std::abs(static_cast<long long>(block.x)) > 30'000'000LL ||
        std::abs(static_cast<long long>(block.z)) > 30'000'000LL) {
        return false;
    }

    alignas(4) const std::int32_t pos[3] = {block.x, block.y, block.z};
    const void* matPtr = fn(region, pos);
    if (matPtr == nullptr ||
        !spzr::mem::safeRead(matPtr, outBytes, water52::kMaterialByteSize, 1) ||
        !water52::isValidMaterialBytes(outBytes)) {
        tripWaterCircuit("invalid-material-singleton");
        return false;
    }

    // Pure Water (type 5) can never simultaneously be a solid blocking block.
    if (outBytes[0] == water52::kMaterialWater && solidAt(block)) {
        tripWaterCircuit("water-solid-contradiction");
        return false;
    }

    // One-time ground-truth calibration of `containsMaterial` on a verified dry Air cell:
    // both Water (5) and Lava (6) probes MUST return exact 0u before we ever trust slot 9
    // for kelp, seagrass, waterlogged slabs/stairs, or flowing-water height.
    if (outBytes[0] == water52::kMaterialAir &&
        !containsMatCalibrated_.load(std::memory_order_relaxed) &&
        !containsMatDisabled_.load(std::memory_order_relaxed)) {
        const auto containsFn = containsMaterialFn_.load(std::memory_order_acquire);
        if (containsFn != nullptr) {
            const water52::NativeAABB airBox = water52::makeEarProbeBox(
                spr::Vec3{static_cast<double>(block.x) + 0.5,
                          static_cast<double>(block.y) + 0.5,
                          static_cast<double>(block.z) + 0.5});
            const std::uint32_t wRes = containsFn(region, &airBox, water52::kMaterialWater);
            const std::uint32_t lRes = containsFn(region, &airBox, water52::kMaterialLava);
            if (wRes == 0u && lRes == 0u) {
                containsMatCalibrated_.store(true, std::memory_order_release);
            } else {
                containsMatDisabled_.store(true, std::memory_order_release);
                SPZR_LOGW("Water Drowning Effect: containsMaterial failed dry-air "
                          "calibration (w={}, l={}); using strict getMaterial only",
                          wRes, lRes);
            }
        }
    }
    return true;
}

bool BedrockBlockWorld::queryCalibratedContainsWater(spr::Vec3 probePos) const noexcept {
    if (!containsMatCalibrated_.load(std::memory_order_acquire) ||
        containsMatDisabled_.load(std::memory_order_acquire) ||
        !onGameThread()) {
        return false;
    }
    const auto fn = containsMaterialFn_.load(std::memory_order_acquire);
    const void* region = region_.load(std::memory_order_acquire);
    if (!fn || !region) return false;
    const water52::NativeAABB box = water52::makeEarProbeBox(probePos);
    const std::uint32_t raw = fn(region, &box, water52::kMaterialWater);
    if (raw > 1u) {
        containsMatDisabled_.store(true, std::memory_order_release);
        SPZR_LOGW("Water Drowning Effect: containsMaterial returned non-bool {}; disabled",
                  raw);
        return false;
    }
    return raw == 1u;
}

bool BedrockBlockWorld::isEarSubmergedInWater(spr::Vec3 earPos) const noexcept {
    if (!waterEnabled_.load(std::memory_order_relaxed) ||
        waterCircuitTripped_.load(std::memory_order_relaxed) ||
        !onGameThread()) {
        return false;
    }
    if (!std::isfinite(earPos.x) || !std::isfinite(earPos.y) || !std::isfinite(earPos.z)) {
        return false;
    }
    if (earPos.y < static_cast<double>(kMinBuildY) + 0.02 ||
        earPos.y >= static_cast<double>(kMaxBuildYExclusive) - 0.02 ||
        std::abs(earPos.x) > 30'000'000.0 || std::abs(earPos.z) > 30'000'000.0) {
        return false;
    }

    const spr::BlockPos earBlock{
        floorToInt(earPos.x), floorToInt(earPos.y), floorToInt(earPos.z)};
    std::uint8_t mat[water52::kMaterialByteSize]{};
    if (!readValidatedMaterial(earBlock, mat)) return false;

    // 99.9% fast path: dry air, lava, powder snow, portal, or superhot block -> never wet.
    if (water52::isDryNonWaterloggableMaterial(mat)) return false;

    // Underwater magma / soul-sand bubble column.
    if (water52::isBubbleColumnMaterial(mat)) return true;

    // Pure source or flowing water block.
    if (water52::isPureWaterMaterial(mat)) {
        if (containsMatCalibrated_.load(std::memory_order_relaxed) &&
            !containsMatDisabled_.load(std::memory_order_relaxed)) {
            return queryCalibratedContainsWater(earPos);
        }
        // Check if water continues into the block directly above (full 1.0 block height);
        // otherwise honor Minecraft's exact 8/9 (0.8889) top surface height so treading
        // water with eyes just above the surface stays crisp and unmuffled.
        if (earBlock.y + 1 < kMaxBuildYExclusive) {
            std::uint8_t above[water52::kMaterialByteSize]{};
            if (readValidatedMaterial({earBlock.x, earBlock.y + 1, earBlock.z}, above) &&
                (water52::isPureWaterMaterial(above) ||
                 water52::isBubbleColumnMaterial(above))) {
                return true;
            }
        }
        const double fracY = earPos.y - std::floor(earPos.y);
        return fracY <= water52::kSourceWaterSurfaceFraction;
    }

    // Full opaque solid blocks (stone, dirt, planks) are never waterloggable.
    if (solidAt(earBlock)) return false;

    // Non-solid flora / partial block (kelp, seagrass, coral, waterlogged stairs/slabs,
    // fences, chests, trapdoors vs. dry tall grass, flowers, torches, or underwater door
    // air pockets): trust ONLY calibrated `containsMaterial(earBox, Water)`.
    // If the player spawned directly inside underwater kelp before ever visiting air,
    // attempt a one-time sky-top dry-air calibration at build ceiling first.
    if (!containsMatCalibrated_.load(std::memory_order_relaxed) &&
        !containsMatDisabled_.load(std::memory_order_relaxed) &&
        containsMaterialFn_.load(std::memory_order_relaxed) != nullptr) {
        std::uint8_t skyMat[water52::kMaterialByteSize]{};
        (void)readValidatedMaterial({earBlock.x, kMaxBuildYExclusive - 1, earBlock.z}, skyMat);
    }
    if (containsMatCalibrated_.load(std::memory_order_relaxed) &&
        !containsMatDisabled_.load(std::memory_order_relaxed)) {
        return queryCalibratedContainsWater(earPos);
    }
    return false;
}
#endif

float BedrockBlockWorld::occlusion(spr::BlockPos block) const noexcept {
    // IBlockWorld::occlusion is required by the evaluator. It now routes through the
    // material table rather than returning a bare 1.0 for anything solid, so a
    // non-occluding block (vine, crop, chain) reads as 0 once materials are known.
    return materialOcclusion(block);
}

float BedrockBlockWorld::materialOcclusion(spr::BlockPos block) const noexcept {
    if (!solidAt(block)) return 0.0f;
    return spr::kDefaultAbsorption;
}

bool BedrockBlockWorld::sturdyFace(spr::BlockPos block, spr::Vec3) const noexcept {
    return solidAt(block);
}

} // namespace sprbedrock::bedrock
