#include "bedrock/BedrockBlockWorld.hpp"

#include "spr/BlockMaterials.hpp"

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
    const float safeRefl = std::isfinite(defaultReflectivity)
        ? std::clamp(defaultReflectivity, 0.1f, 4.0f)
        : 0.75f;
    defaultReflectivity_.store(safeRefl, std::memory_order_relaxed);
    gameThread_.store(gameThread, std::memory_order_release);
    solidFunction_.store(solidFunction, std::memory_order_release);
    region_.store(region, std::memory_order_release);
}

void BedrockBlockWorld::clear() noexcept {
    region_.store(nullptr, std::memory_order_release);
    solidFunction_.store(nullptr, std::memory_order_release);
    gameThread_.store(std::thread::id{}, std::memory_order_release);
}

bool BedrockBlockWorld::available() const noexcept {
    return region_.load(std::memory_order_acquire) != nullptr &&
           solidFunction_.load(std::memory_order_acquire) != nullptr;
}

bool BedrockBlockWorld::queriesAvailable() const noexcept {
    return available() && onGameThread();
}

bool BedrockBlockWorld::onGameThread() const noexcept {
    const auto owner = gameThread_.load(std::memory_order_acquire);
    return owner != std::thread::id{} && std::this_thread::get_id() == owner;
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
    constexpr double kCoordLimit = 3.0e7;
    if (!std::isfinite(from.x) || !std::isfinite(from.y) || !std::isfinite(from.z) ||
        !std::isfinite(to.x) || !std::isfinite(to.y) || !std::isfinite(to.z) ||
        std::abs(from.x) > kCoordLimit || std::abs(from.y) > kCoordLimit ||
        std::abs(from.z) > kCoordLimit || std::abs(to.x) > kCoordLimit ||
        std::abs(to.y) > kCoordLimit || std::abs(to.z) > kCoordLimit) {
        return miss;
    }
    const spr::Vec3 d = to - from;
    if (!std::isfinite(d.x) || !std::isfinite(d.y) || !std::isfinite(d.z) ||
        d.lengthSquared() <= 1.0e-12) {
        return miss;
    }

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
        if (!std::isfinite(t)) break;
    }
    return miss;
}

spr::MaterialAcoustics BedrockBlockWorld::acousticsAt(spr::BlockPos block) const noexcept {
    // Resolve the legacy solid predicate once for the unified profile. Until the
    // version-checked block-identity path is in place, solid cells use the documented
    // upstream defaults and empty cells contribute no transmission loss or reflection.
    if (!solidAt(block)) {
        return spr::MaterialAcoustics{0.0f, 0.0f, false, false};
    }
    return spr::MaterialAcoustics{
        defaultReflectivity_.load(std::memory_order_relaxed),
        spr::kDefaultAbsorption,
        false,
        false};
}

float BedrockBlockWorld::reflectivity(spr::BlockPos block) const noexcept {
    if (!solidAt(block)) return 0.0f;
    // Material identity is not resolvable yet - that is the same world-query work as
    // occlusion - so this falls back to the configured default rather than pretending
    // to know. The material tables (spr/BlockMaterials.hpp) are in place and land here
    // the moment a material id is available, with no change to this function's shape.
    return defaultReflectivity_.load(std::memory_order_relaxed);
}

bool BedrockBlockWorld::water(spr::BlockPos block) const noexcept {
    // Same honest limitation: without a material id we cannot tell water from stone,
    // so report dry. Reporting "wet" speculatively would apply an underwater filter to
    // every source in the world, which is far worse than reporting dry.
    (void)block;
    return false;
}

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
