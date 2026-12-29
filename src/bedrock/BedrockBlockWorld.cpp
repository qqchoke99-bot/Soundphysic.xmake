// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "bedrock/BedrockBlockWorld.hpp"
#include "bedrock/FeatureState.hpp"
#include "bedrock/ShapeProviderStats.hpp"

#include "spr/BlockMaterials.hpp"
#include "spzr/Log.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>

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

bool validBlockPosition(spr::BlockPos block) noexcept {
    return block.y >= kMinBuildY && block.y < kMaxBuildYExclusive &&
           std::abs(static_cast<long long>(block.x)) <= 30'000'000LL &&
           std::abs(static_cast<long long>(block.z)) <= 30'000'000LL;
}

// Door seal probe for a ray that already hit the door's collision panel:
// re-fetch the cell's shape boxes (the same query the raycast used), reproduce
// the hit, and report whether the struck face fills the cell cross-section. A
// closed panel's broad face fills it (full seal, no leak factor); an open
// panel's thin edge does not (the non-full-block leak factor applies). Anything
// unreadable fails closed to a full seal - an unknown shape must not become a
// transparent door.
bool doorFaceSealsUncached(const BedrockBlockWorld& world, void* region,
                           spr::BlockPos block, spr::Vec3 rayFrom,
                           spr::Vec3 rayTo) noexcept;
//
// Device diagnostic: logs whenever a cell's seal verdict CHANGES (rate
// limited). If the collector returned stale closed/open boxes on device,
// this line shows the verdict flipping (or never flipping) exactly when the
// player opens/breaks the door - the decider for the "muffle persists"
// bug report.
bool doorFaceSealsProbe(const BedrockBlockWorld& world, void* region,
                        spr::BlockPos block, spr::Vec3 rayFrom,
                        spr::Vec3 rayTo) noexcept {
    const bool seals = doorFaceSealsUncached(world, region, block, rayFrom, rayTo);
    static spr::BlockPos lastCell{std::numeric_limits<std::int32_t>::min(),
                                  std::numeric_limits<std::int32_t>::min(),
                                  std::numeric_limits<std::int32_t>::min()};
    static int lastVerdict = -1;
    static double lastLogSec = -1.0;
    const int verdict = seals ? 1 : 0;
    if (block.x != lastCell.x || block.y != lastCell.y ||
        block.z != lastCell.z || verdict != lastVerdict) {
        const double nowSec = std::chrono::duration<double>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (nowSec - lastLogSec >= 1.0) {
            SPZR_LOGW("door seal: cell=({},{},{}) sealed={} (verdict changed)",
                      block.x, block.y, block.z, seals);
            lastLogSec = nowSec;
        }
        lastCell = block;
        lastVerdict = verdict;
    }
    return seals;
}
// Pre-diagnostic body (renamed for the probe wrapper above).
bool doorFaceSealsUncached(const BedrockBlockWorld& world, void* region,
                           spr::BlockPos block, spr::Vec3 rayFrom,
                           spr::Vec3 rayTo) noexcept {
    if (!region) return true;
    std::array<spr::VoxelBox, 8> boxes{};
    std::size_t count = 0;
    const std::int32_t pos[3] = {block.x, block.y, block.z};
    if (!world.fetchShapeBoxes(region, pos, boxes.data(), boxes.size(), &count) ||
        count == 0 || count > boxes.size()) {
        return true;
    }
    const spr::Vec3 offset{static_cast<double>(block.x), static_cast<double>(block.y),
                           static_cast<double>(block.z)};
    double nearest = 2.0;
    std::size_t nearestIdx = 0;
    spr::Vec3 nearestNormal{};
    bool found = false;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& b = boxes[i];
        const auto axis = [](double lo, double hi) noexcept {
            return std::isfinite(lo) && std::isfinite(hi) && lo >= 0 && hi <= 1 && lo < hi;
        };
        if (!axis(b.min.x, b.max.x) || !axis(b.min.y, b.max.y) ||
            !axis(b.min.z, b.max.z)) {
            return true; // corrupt collector output -> fail closed
        }
        const spr::VoxelBox worldBox{b.min + offset, b.max + offset};
        const auto hit = spr::intersectVoxelBox(rayFrom, rayTo, worldBox);
        if (hit.hit && hit.fraction < nearest) {
            nearest = hit.fraction;
            nearestIdx = i;
            nearestNormal = hit.normal;
            found = true;
        }
    }
    if (!found || nearestNormal.lengthSquared() < 0.25) return true;
    const auto fills = [](double lo, double hi) noexcept {
        return lo <= 1.0e-4 && hi >= 1.0 - 1.0e-4;
    };
    const auto& b = boxes[nearestIdx];
    if (std::abs(nearestNormal.x) > 0.5) {
        return fills(b.min.y, b.max.y) && fills(b.min.z, b.max.z);
    }
    if (std::abs(nearestNormal.y) > 0.5) {
        return fills(b.min.x, b.max.x) && fills(b.min.z, b.max.z);
    }
    return fills(b.min.x, b.max.x) && fills(b.min.y, b.max.y);
}

} // namespace

void BedrockBlockWorld::bind(void* region, SolidFn solidFunction,
                             std::thread::id gameThread,
                             float defaultReflectivity,
                             BlockIdentityFn identityFunction) noexcept {
    // The provider is only verified for the binding it was installed against.
    // bind runs every frame, so retain it only while all binding identities match.
    if (region_.load(std::memory_order_acquire) != region ||
        solidFunction_.load(std::memory_order_acquire) != solidFunction ||
        gameThread_.load(std::memory_order_acquire) != gameThread)
        shapeFunction_.store(nullptr, std::memory_order_release);
    const float safeRefl = std::isfinite(defaultReflectivity)
        ? std::clamp(defaultReflectivity, 0.1f, 4.0f)
        : 0.75f;
    defaultReflectivity_.store(safeRefl, std::memory_order_relaxed);
    gameThread_.store(gameThread, std::memory_order_release);
    solidFunction_.store(solidFunction, std::memory_order_release);
    identityFunction_.store(identityFunction, std::memory_order_release);
    region_.store(region, std::memory_order_release);
}

void BedrockBlockWorld::setVerifiedShapeProvider(ShapeFn fn) noexcept {
    // Call only from the bound game thread. The 1.26.62 Newer Support build
    // installs a version-verified provider (copyBlockShape2662); tests install
    // synthetic shapes. A null fn clears the provider back to the solid-cube
    // fallback.
    if (!onGameThread()) return;
    const bool wasBound = shapeFunction_.load(std::memory_order_relaxed) != nullptr;
    shapeFunction_.store(fn, std::memory_order_release);
    if (fn && !wasBound) {
        static std::atomic<bool> loggedFirstBind{false};
        if (!loggedFirstBind.exchange(true, std::memory_order_relaxed)) {
            SPZR_LOGI("collision-shape provider bound (per-cell collector active; "
                      "the 5s 'shape provider' line reports what it returns)");
        }
    }
}

void BedrockBlockWorld::setVerifiedTypePtrProvider(BlockTypePtrFn fn) noexcept {
    // Call only from the bound game thread (same contract as the shape
    // provider). Null clears the air short-circuit back to collector-only.
    if (!onGameThread()) return;
    typePtrFunction_.store(fn, std::memory_order_release);
}

namespace {
bool nameEndsWith(const char* name, const std::size_t nameLen,
                  const char* suffix) noexcept {
    const std::size_t suffixLen = std::strlen(suffix);
    return nameLen >= suffixLen &&
           std::memcmp(name + nameLen - suffixLen, suffix, suffixLen) == 0;
}

// The voxel-shape audit (user suggestion): classify a block by identity
// name once per type.
//
//   kFlatExact / kFlatSuffix - flat or 2d decorations. They lie on a
//   surface, hang on a wall, or are thinner than a step: rays pass through
//   them and they never attenuate sound (rails, wires, torches, signs,
//   carpets, lichen). This is a deliberate acoustic-model choice, so the
//   list is conservative - doors, trapdoors, fences, gates, slabs, stairs,
//   walls, panes and bars are NEVER eligible; those carry real geometry
//   and the door seal stays sacred.
//
//   kFullExact / kFullSuffix - always-full cubes across every block state
//   (terrain and building families). Never trusted blind: the first cell
//   still runs the collector and only a confirmed single [0,1]^3 box is
//   memoized, so a wrong entry (pumpkin_stem matching "_stem") demotes
//   itself instead of lying. Omissions just keep today's position path.
constexpr const char* kFlatExact[] = {
    "minecraft:redstone_wire", "minecraft:lever",        "minecraft:vine",
    "minecraft:glow_lichen",   "minecraft:sculk_vein",    "minecraft:snow",
    "minecraft:end_rod",       "minecraft:tripwire",      "minecraft:tripwire_hook",
    "minecraft:string",        "minecraft:repeater",      "minecraft:comparator",
};
constexpr const char* kFlatSuffix[] = {
    "_rail", "_torch", "_button", "_pressure_plate",
    "_sign", "_banner", "_carpet", "_ladder",
};
constexpr const char* kFullExact[] = {
    "minecraft:stone",         "minecraft:granite",       "minecraft:diorite",
    "minecraft:andesite",      "minecraft:deepslate",     "minecraft:tuff",
    "minecraft:calcite",       "minecraft:dirt",          "minecraft:mud",
    "minecraft:gravel",        "minecraft:sand",          "minecraft:red_sand",
    "minecraft:clay",          "minecraft:grass_block",   "minecraft:netherrack",
    "minecraft:basalt",        "minecraft:blackstone",    "minecraft:soul_soil",
    "minecraft:terracotta",    "minecraft:obsidian",      "minecraft:crying_obsidian",
    "minecraft:ice",           "minecraft:packed_ice",    "minecraft:blue_ice",
    "minecraft:snow_block",    "minecraft:bricks",        "minecraft:mycelium",
    "minecraft:podzol",        "minecraft:crimson_nylium","minecraft:warped_nylium",
    "minecraft:nether_wart_block", "minecraft:warped_wart_block",
    "minecraft:mushroom_stem", "minecraft:bamboo_block",
};
constexpr const char* kFullSuffix[] = {
    "_ore", "_terracotta", "_concrete", "_concrete_powder", "_wool",
    "_planks", "_log", "_wood", "_stem", "_hyphae", "_stone", "_sand", "_dirt",
};

// 1 air, 2 other, 3 flat/2d non-blocking, 4 full-cube candidate.
std::uint8_t classifyBlockName(const char* name) noexcept {
    if (!name || !name[0]) return 2;
    if (std::strcmp(name, "minecraft:air") == 0) return 1;
    const std::size_t len = std::strlen(name);
    for (const char* flat : kFlatExact) {
        if (std::strcmp(name, flat) == 0) return 3;
    }
    for (const char* suffix : kFlatSuffix) {
        if (nameEndsWith(name, len, suffix)) return 3;
    }
    for (const char* full : kFullExact) {
        if (std::strcmp(name, full) == 0) return 4;
    }
    for (const char* suffix : kFullSuffix) {
        if (nameEndsWith(name, len, suffix)) return 4;
    }
    return 2;
}
} // namespace

std::uint8_t BedrockBlockWorld::classifyType(void* region,
                                             const std::int32_t* pos,
                                             const void* type) const noexcept {
    if (!type) return 2;
    // Multiplicative mix: raw pointer modulo is alignment-degenerate (8-byte
    // aligned singletons touch only 8 of the slots), so conflicting types
    // kept evicting each other's classification. Pure hash quality; the
    // match and fallback semantics are unchanged.
    const auto kindKey = static_cast<std::uint32_t>(
        (reinterpret_cast<std::uintptr_t>(type) >> 4) * 2654435761u);
    auto& slot = typeKinds_[kindKey % kTypeKindCacheSize];
    if (slot.type == type && slot.kind != 0) return slot.kind;
    std::uint8_t kind = 2;
    const auto identity = identityFunction_.load(std::memory_order_acquire);
    if (identity) {
        char name[64] = {};
        if (identity(region, pos, name, sizeof(name))) {
            kind = classifyBlockName(name);
        }
    }
    // A failed classification stores "other": that type then always takes
    // the collector path (slower, never wrong). Air and the name lists are
    // stateless truths, so a successful classification can never go stale.
    slot.type = type;
    slot.kind = kind;
    return kind;
}

void BedrockBlockWorld::clear() noexcept {
    shapeFunction_.store(nullptr, std::memory_order_release);
    typePtrFunction_.store(nullptr, std::memory_order_release);
    region_.store(nullptr, std::memory_order_release);
    solidFunction_.store(nullptr, std::memory_order_release);
    identityFunction_.store(nullptr, std::memory_order_release);
    gameThread_.store(std::thread::id{}, std::memory_order_release);
    for (auto& slot : typeKinds_) slot = {};
    for (auto& memo : typeShape_) memo = {};
    for (auto& memo : typeMaterials_) memo = {};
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

void BedrockBlockWorld::beginQueryFrame() noexcept {
    if (!onGameThread()) return;
    frameSec_ = std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (++cacheEpoch_ == 0) {
        for (auto& entry : solidCache_) entry.epoch = 0;
        cacheEpoch_ = 1;
    }
#if defined(SPZR_NEWER_SUPPORT)
    // Cumulative shape-provider stats, at most one line every 5 s: proves
    // whether the collector ran this session, how often it succeeded or was
    // rejected and at which stage, whether a provider was bound at all, and
    // whether ray hits came from collector boxes or the full-cube fallback.
    static std::atomic<std::int64_t> nextShapeReportMs{0};
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    auto nextMs = nextShapeReportMs.load(std::memory_order_relaxed);
    if (nowMs >= nextMs && nextShapeReportMs.compare_exchange_strong(
            nextMs, nowMs + 5000, std::memory_order_relaxed)) {
        namespace stats = shapestats;
        const auto stageFail = [](stats::Stage stage) {
            return stats::stageFails[static_cast<std::size_t>(stage)]
                .load(std::memory_order_relaxed);
        };
        const auto calls = stats::calls.load(std::memory_order_relaxed);
        const auto ok = stats::ok.load(std::memory_order_relaxed);
        SPZR_LOGI(
            "shape provider: calls={} ok={} empty={} full={} partial={} fail={} noProvider={} "
            "hits shape={} solid={} cache={} air={} failStages[gate={} getter={} legacy={} vtable={} "
            "collector={} vector={} clip={}]",
            calls, ok, stats::empty.load(std::memory_order_relaxed),
            stats::full.load(std::memory_order_relaxed),
            stats::partial.load(std::memory_order_relaxed), calls - ok,
            stats::noProvider.load(std::memory_order_relaxed),
            stats::shapeHits.load(std::memory_order_relaxed),
            stats::solidHits.load(std::memory_order_relaxed),
            stats::cacheHits.load(std::memory_order_relaxed),
            stats::airShortCircuits.load(std::memory_order_relaxed),
            stageFail(stats::Stage::Gate), stageFail(stats::Stage::Getter),
            stageFail(stats::Stage::Legacy), stageFail(stats::Stage::Vtable),
            stageFail(stats::Stage::Collector), stageFail(stats::Stage::Vector),
            stageFail(stats::Stage::Clip));
    }
#endif
}

bool BedrockBlockWorld::captureJavaSnapshot(spr::java_snapshot::Snapshot& out,
                                             std::size_t queryLimit) const {
    // Keep this opt-in and bounded; each sampled voxel is an extra game-thread
    // query independent of the 400 room-ray budget. Never silently infer air.
    constexpr std::size_t kMaxSnapshotQueries = 1024;
    if (!queriesAvailable()) return false;
    const auto initialRegion = region_.load(std::memory_order_acquire);
    const auto initialFn = solidFunction_.load(std::memory_order_acquire);
    spr::java_snapshot::Snapshot candidate;
    candidate.regionEpoch = out.regionEpoch;
    candidate.capturedTick = out.capturedTick;
    candidate.x = out.x; candidate.y = out.y; candidate.z = out.z;
    candidate.sx = out.sx; candidate.sy = out.sy; candidate.sz = out.sz;
    const auto sample = [this](int x, int y, int z) noexcept {
        const spr::BlockPos p{x, y, z};
        if (!validBlockPosition(p)) return spr::java_snapshot::Cell::Unknown;
        return solidAt(p) ? spr::java_snapshot::Cell::Solid
                          : spr::java_snapshot::Cell::Unknown;
    };
    if (!spr::java_snapshot::capture(candidate, std::min(queryLimit, kMaxSnapshotQueries), sample) ||
        !queriesAvailable() || region_.load(std::memory_order_acquire) != initialRegion ||
        solidFunction_.load(std::memory_order_acquire) != initialFn) return false;
    out.cells.swap(candidate.cells);
    return true;
}

bool BedrockBlockWorld::captureJavaSnapshotFrame(spr::java_snapshot::Snapshot& request,
                                                  std::size_t queryLimit,
                                                  std::vector<std::uint8_t>& frame) const {
    frame.clear();
    if (!captureJavaSnapshot(request, queryLimit)) return false;
    if (!spr::java_snapshot::encodeFrame(request, frame)) {
        frame.clear();
        return false;
    }
    return true;
}

bool BedrockBlockWorld::solidAt(spr::BlockPos block) const noexcept {
    const auto fn = solidFunction_.load(std::memory_order_acquire);
    void* region = region_.load(std::memory_order_acquire);
    if (!fn || !region || !onGameThread()) return false;
    if (!validBlockPosition(block)) return false;
    // Direct-mapped bounded cache; collisions are misses, never false hits.
    const auto hash = (static_cast<std::uint32_t>(block.x) * 73856093u) ^
                      (static_cast<std::uint32_t>(block.y) * 19349663u) ^
                      (static_cast<std::uint32_t>(block.z) * 83492791u);
    auto& entry = solidCache_[hash % kSolidCacheSize];
    if (cacheEpoch_ != 0 && entry.epoch == cacheEpoch_ && entry.region == region &&
        entry.function == fn && same(entry.position, block)) return entry.solid;
    alignas(4) const std::int32_t position[3] = {block.x, block.y, block.z};
    const bool solid = fn(region, position);
    if (cacheEpoch_ != 0) entry = {block, region, fn, cacheEpoch_, solid};
    return solid;
}

// Per-frame shape-box cache entry classes (mirrors the provider stats buckets).
namespace {
enum ShapeCacheKind : std::uint8_t {
    kShapeKindUnset = 0,
    kShapeKindEmpty = 1,
    kShapeKindFull = 2,
    kShapeKindPartial = 3,
};
} // namespace

bool BedrockBlockWorld::fetchShapeBoxes(void* region, const std::int32_t* pos,
                                        spr::VoxelBox* out, std::size_t cap,
                                        std::size_t* count) const noexcept {
    if (count) *count = 0;
    if (!region || !pos || !out || !count || cap == 0) return false;
    // Voxel-shapes switch (RT Audio card): Off makes every query behave as if
    // no shape provider were bound - the game's collector is never entered and
    // the DDA falls back to the cheap solid check (doors read as open,
    // slabs/stairs as full blocks).
    const auto fn = FeatureState::instance().voxelShapesEnabled()
        ? shapeFunction_.load(std::memory_order_acquire)
        : nullptr;
    if (!fn || !onGameThread()) return false;
    // 4-way set-associative shape-box cache in front of the game collector.
    // Rays re-cross the same cells constantly - room rays share their first
    // steps, offset occlusion rays are near-parallel - and every provider
    // call runs the full collector chain (getter, vtable, vector alloc/free,
    // clip). On device that is microseconds per cell and was measured as
    // ~60% of trace time. A busy multi-source frame examines 8-16k distinct
    // cells, so the old direct-mapped layouts evicted each other inside one
    // pass; four ways per set keep the working set resident at the same
    // entry budget. Partial shapes stay frame-scoped via cacheEpoch_ (a door
    // flip is seen next frame, the same contract as solidCache_); empty and
    // full-cube cells persist for the fixed kShapeRevalidateSec interval
    // because a block edit that changes their class is bounded by that
    // interval, and they hold no state a reverb or occlusion consumer can
    // observe sooner than the next measurement. Collisions are misses, never
    // false hits. Provider failures are not cached so the per-stage failure
    // stats stay exact.
    const auto hash = (static_cast<std::uint32_t>(pos[0]) * 73856093u) ^
                      (static_cast<std::uint32_t>(pos[1]) * 19349663u) ^
                      (static_cast<std::uint32_t>(pos[2]) * 83492791u);
    const std::size_t set = static_cast<std::size_t>(hash) % kShapeCacheSets;
    const spr::BlockPos cell{pos[0], pos[1], pos[2]};
    // Clock is only needed to age the persistent empty/full entries; partial
    // shapes compare frame epochs and never consult it.
    // Sampled once per query frame, not per cell. Falling back to a live read keeps the
    // aging correct for the first query of a frame (and for any caller that never ran
    // beginQueryFrame), instead of aging every entry against epoch 0.
    const double nowSec = frameSec_ > 0.0
        ? frameSec_
        : std::chrono::duration<double>(
              std::chrono::steady_clock::now().time_since_epoch()).count();
    ShapeCacheEntry* match = nullptr;
    ShapeCacheEntry* refresh = nullptr;
    ShapeCacheEntry* vacant = nullptr;
    for (std::size_t way = 0; way < kShapeCacheWays; ++way) {
        ShapeCacheEntry& entry = shapeCache_[set * kShapeCacheWays + way];
        if (entry.kind == kShapeKindUnset) {
            if (!vacant) vacant = &entry;
            continue;
        }
        if (entry.region != region || entry.function != fn ||
            !same(entry.position, cell)) {
            continue;
        }
        // Partial shapes (door/slab/fence/snow/trapdoor/stair) are
        // frame-scoped so a state flip is observed next frame; empty and full
        // cubes persist across frames until the revalidation interval
        // expires - rays over unchanged geometry then cost a comparison
        // instead of a game collector round-trip.
        const bool usable = entry.kind == kShapeKindPartial
            ? entry.epoch == cacheEpoch_
            : (nowSec - entry.verifiedSec) < kShapeRevalidateSec;
        if (usable && entry.count <= cap) {
            match = &entry;
            break;
        }
        if (!refresh) refresh = &entry;
    }
    if (match) {
        for (std::uint32_t i = 0; i < match->count; ++i) out[i] = match->boxes[i];
        *count = match->count;
        shapestats::cacheHits.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // Store target: refresh a matching-but-stale way in place, else a vacant
    // way, else the per-set round-robin victim. Stored count exceeding this
    // caller's cap or an aged entry simply falls through to the provider.
    ShapeCacheEntry* store = refresh ? refresh : vacant;
    if (!store) {
        const std::size_t victim = shapeClock_[set] % kShapeCacheWays;
        store = &shapeCache_[set * kShapeCacheWays + victim];
        shapeClock_[set] = static_cast<std::uint8_t>((victim + 1) % kShapeCacheWays);
    }
    // Air short-circuit (heavy optimize): open-field rays cross dozens of
    // never-before-seen positions per ray and ~97% of logged collector calls
    // were air. Read the BlockType singleton (one getBlock + one field load)
    // and compare against the air type learned once through the identity
    // reader - air has no state, so the classification cannot go stale. The
    // verified-empty answer is stored in the position cache below exactly
    // like a collector answer, so the next visit skips the type read too.
    bool answeredWithoutProvider = false;
    const auto typeFn = typePtrFunction_.load(std::memory_order_acquire);
    void* type = nullptr;
    const bool haveType =
        typeFn != nullptr && typeFn(region, pos, &type) && type != nullptr;
    // The voxel-shape audit runs once per type (memoized name read): air and
    // flat/2d decorations answer without the collector at all; full-cube
    // candidates and other types consult the type-level shape memo below.
    std::uint8_t typeClass = 2;
    std::size_t typeSlot = 0;
    if (haveType) {
        typeClass = classifyType(region, pos, type);
        if (typeClass == 1) {
            *count = 0;
            answeredWithoutProvider = true;
            shapestats::airShortCircuits.fetch_add(1, std::memory_order_relaxed);
        } else if (typeClass == 3) {
            // Flat/2d: the sound model passes rays through surface
            // decorations (user's audit). Name-gated and permanent; the
            // position entry below still records the empty answer.
            *count = 0;
            answeredWithoutProvider = true;
            shapestats::typeShapeShortCircuits.fetch_add(
                1, std::memory_order_relaxed);
        } else {
            typeSlot = static_cast<std::size_t>(
                (reinterpret_cast<std::uintptr_t>(type) >> 4) * 2654435761u) %
                kTypeShapeCacheSize;
            const TypeShapeEntry& memo = typeShape_[typeSlot];
            if (memo.type == type && memo.region == region &&
                memo.function == fn) {
                if (memo.shapeKind == 2) {
                    // Confirmed always-full: synthesize the unit box. A name
                    // truth, so it persists while the provider binding
                    // matches - no TTL, re-confirmed by the guard on any
                    // binding change.
                    out[0] = spr::VoxelBox{{0.0, 0.0, 0.0}, {1.0, 1.0, 1.0}};
                    *count = 1;
                    answeredWithoutProvider = true;
                    shapestats::typeShapeShortCircuits.fetch_add(
                        1, std::memory_order_relaxed);
                } else if (memo.shapeKind == 1 &&
                           (nowSec - memo.verifiedSec) < kShapeRevalidateSec) {
                    *count = 0;
                    answeredWithoutProvider = true;
                    shapestats::typeShapeShortCircuits.fetch_add(
                        1, std::memory_order_relaxed);
                }
            }
        }
    }
    if (!answeredWithoutProvider &&
        (!fn(region, pos, out, cap, count) || *count > cap)) {
        *count = 0;
        return false;
    }
    if (cacheEpoch_ != 0 && haveType && !answeredWithoutProvider) {
        if (*count == 0) {
            typeShape_[typeSlot] =
                TypeShapeEntry{type, region, fn, nowSec, 1};
        } else if (typeClass == 4 && *count == 1) {
            // Full-cube confirmation: only an always-full-candidate name
            // whose collector answer is a single [0,1]^3 box is memoized.
            // A wrong list entry (state-dependent shape) fails this check
            // and demotes the type to the ordinary position path.
            const spr::VoxelBox& b = out[0];
            const bool fullCube =
                b.min.x <= 1.0e-4 && b.min.y <= 1.0e-4 && b.min.z <= 1.0e-4 &&
                b.max.x >= 1.0 - 1.0e-4 && b.max.y >= 1.0 - 1.0e-4 &&
                b.max.z >= 1.0 - 1.0e-4;
            if (fullCube) {
                typeShape_[typeSlot] =
                    TypeShapeEntry{type, region, fn, nowSec, 2};
            } else {
                const auto kindKey = static_cast<std::uint32_t>(
                    (reinterpret_cast<std::uintptr_t>(type) >> 4) *
                    2654435761u);
                auto& kindSlot = typeKinds_[kindKey % kTypeKindCacheSize];
                if (kindSlot.type == type) kindSlot.kind = 2;
            }
        }
    }
    if (cacheEpoch_ != 0 && *count <= 8) {
        store->epoch = cacheEpoch_;
        store->region = region;
        store->function = fn;
        store->position = cell;
        store->count = static_cast<std::uint32_t>(*count);
        if (*count == 0) {
            store->kind = kShapeKindEmpty;
        } else if (*count == 1) {
            // Same full-cube test the provider stats use: a single box spanning
            // the whole cell is a solid cube; anything else is partial geometry.
            const spr::VoxelBox& b = out[0];
            const bool fullCube =
                b.min.x <= 1.0e-4 && b.min.y <= 1.0e-4 && b.min.z <= 1.0e-4 &&
                b.max.x >= 1.0 - 1.0e-4 && b.max.y >= 1.0 - 1.0e-4 &&
                b.max.z >= 1.0 - 1.0e-4;
            store->kind = fullCube ? kShapeKindFull : kShapeKindPartial;
        } else {
            store->kind = kShapeKindPartial;
        }
        store->verifiedSec = nowSec;
        for (std::uint32_t i = 0; i < store->count; ++i) store->boxes[i] = out[i];
    }
    return true;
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
        bool shapeKnown = false;
        if ((!ignore || !same(cell, *ignore)) && validBlockPosition(cell)) {
            // Gated like fetchShapeBoxes: voxel-shapes Off makes the provider
            // read as unbound, so cells count as noProvider and use solidAt.
            const auto shapeFn = FeatureState::instance().voxelShapesEnabled()
                ? shapeFunction_.load(std::memory_order_acquire)
                : nullptr;
            void* region = region_.load(std::memory_order_acquire);
            if (shapeFn && region) {
                std::array<spr::VoxelBox, 8> boxes{};
                std::size_t count = 0;
                const std::int32_t pos[3] = {cell.x, cell.y, cell.z};
                if (fetchShapeBoxes(region, pos, boxes.data(), boxes.size(), &count) &&
                    count <= boxes.size()) {
                    bool valid = true, found = false;
                    double nearest = 2.0;
                    spr::Vec3 hitNormal{};
                    for (std::size_t j = 0; j < count; ++j) {
                        const auto& b = boxes[j];
                        const auto axis = [](double lo, double hi) noexcept {
                            return std::isfinite(lo) && std::isfinite(hi) && lo >= 0 && hi <= 1 && lo < hi;
                        };
                        if (!axis(b.min.x,b.max.x) || !axis(b.min.y,b.max.y) || !axis(b.min.z,b.max.z)) {
                            valid = false; break;
                        }
                        const spr::Vec3 offset{static_cast<double>(cell.x), static_cast<double>(cell.y),
                                               static_cast<double>(cell.z)};
                        const spr::VoxelBox worldBox{b.min + offset, b.max + offset};
                        const auto hit = spr::intersectVoxelBox(from, to, worldBox);
                        if (hit.hit && hit.fraction + kEpsilon >= t && hit.fraction < nearest) {
                            nearest = hit.fraction; hitNormal = hit.normal; found = true;
                        }
                    }
                    if (valid) {
                        shapeKnown = true;
                        if (found) {
                            // A start-inside normal is ambiguous. Match the full-cube
                            // fallback instead of returning a zero normal to callers.
                            if (hitNormal.lengthSquared() < kEpsilon) {
                                hitNormal = normal;
                                if (hitNormal.lengthSquared() < kEpsilon) {
                                    const double ax = std::abs(d.x), ay = std::abs(d.y), az = std::abs(d.z);
                                    hitNormal = ax >= ay && ax >= az ? spr::Vec3{double(-stepX),0,0} :
                                                ay >= az ? spr::Vec3{0,double(-stepY),0} :
                                                           spr::Vec3{0,0,double(-stepZ)};
                                }
                            }
                            shapestats::shapeHits.fetch_add(1, std::memory_order_relaxed);
                            return {true, from + d * nearest, hitNormal, cell};
                        }
                    }
                }
            } else {
                shapestats::noProvider.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if ((!ignore || !same(cell, *ignore)) && !shapeKnown && solidAt(cell)) {
            if (normal.lengthSquared() < kEpsilon) {
                const double ax = std::abs(d.x), ay = std::abs(d.y), az = std::abs(d.z);
                normal = ax >= ay && ax >= az ? spr::Vec3{static_cast<double>(-stepX), 0, 0} :
                         ay >= az ? spr::Vec3{0, static_cast<double>(-stepY), 0} :
                                    spr::Vec3{0, 0, static_cast<double>(-stepZ)};
            }
            shapestats::solidHits.fetch_add(1, std::memory_order_relaxed);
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
    return acousticsAtImpl(block, false, {}, {});
}

spr::MaterialAcoustics BedrockBlockWorld::acousticsAtRayHit(
    spr::BlockPos block, spr::Vec3 rayFrom, spr::Vec3 rayTo) const noexcept {
    return acousticsAtImpl(block, true, rayFrom, rayTo);
}

spr::MaterialAcoustics BedrockBlockWorld::acousticsAtImpl(
    spr::BlockPos block, bool rayHit, spr::Vec3 rayFrom, spr::Vec3 rayTo) const noexcept {
    const auto fallback = [this]() noexcept {
        return spr::MaterialAcoustics{
            defaultReflectivity_.load(std::memory_order_relaxed),
            spr::kDefaultAbsorption,
            false,
            false};
    };
    const auto empty = []() noexcept {
        return spr::MaterialAcoustics{0.0f, 0.0f, false, false};
    };
    const auto logRay = [&](const char* result, std::string_view id,
                            const spr::MaterialAcoustics& profile) noexcept {
        if (!rayHit) return;
        static std::atomic<std::uint64_t> matchedCount{0};
        static std::atomic<std::uint64_t> unmappedCount{0};
        static std::atomic<std::uint64_t> unknownCount{0};
        static std::atomic<std::int64_t> nextReportMs{0};
        if (std::strcmp(result, "matched") == 0) {
            matchedCount.fetch_add(1, std::memory_order_relaxed);
        } else if (std::strcmp(result, "unmapped-fallback") == 0) {
            unmappedCount.fetch_add(1, std::memory_order_relaxed);
        } else {
            unknownCount.fetch_add(1, std::memory_order_relaxed);
        }

        const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        auto nextMs = nextReportMs.load(std::memory_order_relaxed);
        if (nowMs < nextMs || !nextReportMs.compare_exchange_strong(
                nextMs, nowMs + 5000, std::memory_order_relaxed)) {
            return;
        }
        const auto matched = matchedCount.exchange(0, std::memory_order_relaxed);
        const auto unmapped = unmappedCount.exchange(0, std::memory_order_relaxed);
        const auto unknown = unknownCount.exchange(0, std::memory_order_relaxed);
        SPZR_LOGI("BAR ray-hit summary (5s): matched={} unmapped={} unknown={}; "
                  "last={} block={} pos=({},{},{}) "
                  "ray=({:.1f},{:.1f},{:.1f})->({:.1f},{:.1f},{:.1f}) "
                  "reflectivity={:.2f} absorption={:.2f} diffuse={} fluid={}",
                  matched, unmapped, unknown, result, id.empty() ? "unknown" : id,
                  block.x, block.y, block.z, rayFrom.x, rayFrom.y, rayFrom.z,
                  rayTo.x, rayTo.y, rayTo.z, profile.reflectivity,
                  profile.absorption, profile.diffuse, profile.fluid);
    };

    // Type-level material memo (see TypeMaterialEntry). A hit on a type already resolved
    // returns immediately: no identity call, no string work. Only the game thread ever
    // reaches here, and the cache is cleared with the world binding.
    const auto typeFn = typePtrFunction_.load(std::memory_order_acquire);
    const void* memoIdentity = reinterpret_cast<const void*>(
        identityFunction_.load(std::memory_order_acquire));
    void* regionForType = region_.load(std::memory_order_acquire);
    TypeMaterialEntry* typeEntry = nullptr;
    if (typeFn != nullptr && regionForType != nullptr && onGameThread() &&
        validBlockPosition(block)) {
        alignas(4) const std::int32_t typePosition[3] = {block.x, block.y, block.z};
        void* type = nullptr;
        if (typeFn(regionForType, typePosition, &type) && type != nullptr) {
            // Full 64-bit mix (splitmix64 finalizer). A shifted pointer multiply
            // leaves 16-byte-adjacent singletons in the same slot, so types that are
            // allocated side by side would evict each other on every hit and turn the
            // memo into a pure loss. Mixing the raw address spreads them.
            std::uint64_t h = static_cast<std::uint64_t>(
                reinterpret_cast<std::uintptr_t>(type));
            h ^= h >> 33;
            h *= 0xff51afd7ed558ccdULL;
            h ^= h >> 33;
            typeEntry = &typeMaterials_[static_cast<std::size_t>(h % kTypeMaterialCacheSize)];
            if (typeEntry->type != type) {
                *typeEntry = TypeMaterialEntry{};
                typeEntry->type = type;
            } else if (typeEntry->identity != memoIdentity) {
                typeEntry->kind = 0; // resolved through a different provider
                typeEntry->identity = memoIdentity;
            } else if (typeEntry->kind == 1) {
                return typeEntry->profile;
            } else if (typeEntry->kind == 2 && !rayHit) {
                // Released door identity on the non-ray-hit path: the table has no entry
                // and the voxel is non-solid, which is the empty profile.
                return empty();
            }
        }
    }

    // Resolve BAR per ray collision, but summarize diagnostics at most once every five
    // seconds. Per-hit logcat output overwhelmed the launcher overlay's bounded Java
    // heap; profile resolution and application remain per hit. General block queries
    // use acousticsAt() and remain quiet.
    std::array<char, 128> identifier{};
    std::string_view resolvedId{};
    const auto identityFn = identityFunction_.load(std::memory_order_acquire);
    void* region = region_.load(std::memory_order_acquire);
    if (identityFn && region && onGameThread() && validBlockPosition(block)) {
        alignas(4) const std::int32_t position[3] = {block.x, block.y, block.z};
        if (identityFn(region, position, identifier.data(), identifier.size())) {
            const auto* terminator = static_cast<const char*>(
                std::memchr(identifier.data(), '\0', identifier.size()));
            if (terminator && terminator != identifier.data()) {
                resolvedId = std::string_view(
                    identifier.data(), static_cast<std::size_t>(terminator - identifier.data()));
                spr::MaterialAcoustics profile{};
                if (spr::blockAcoustics(resolvedId, &profile)) {
                    if (typeEntry != nullptr) {
                        typeEntry->kind = 1;
                        typeEntry->identity = memoIdentity;
                        typeEntry->profile = profile;
                    }
                    logRay("matched", resolvedId, profile);
                    return profile;
                }
                // Direct-occlusion ray hits on doors: doors are non-solid
                // voxels, so the material table above misses and the solid
                // fallback below returns an empty profile - a closed panel
                // would pass sound straight through (device log: wooden_door
                // -> unknown-nonsolid, absorption=0.00). Give the hit the full
                // door absorption; `sealed` records whether the struck face
                // fills the cell so a clipped open-panel edge keeps the
                // non-full-block leak factor. rayHit-only: reverb probes query
                // through acousticsAt() and must keep the empty profile, and
                // reflectivity stays 0 so echo/reverb energy is untouched.
                // Doors must never be memoised as a profile (the sealed-panel
                // verdict is per position), but remembering that a type IS a door
                // still skips the identity read and the table miss next time.
                const bool doorId = spr::doorBlockId(resolvedId);
                if (typeEntry != nullptr && doorId) {
                    typeEntry->kind = 2;
                    typeEntry->identity = memoIdentity;
                }
                if (rayHit && doorId) {
                    profile = spr::MaterialAcoustics{
                        0.0f, spr::kDefaultAbsorption, false, false};
                    profile.sealed = doorFaceSealsProbe(
                        *this, region, block, rayFrom, rayTo);
                    logRay("matched", resolvedId, profile);
                    return profile;
                }
            }
        }
    }

    // Unknown IDs use the runtime-configured conservative fallback for solid voxels,
    // while unknown non-solids (air/unmapped fluids) contribute no false wall profile.
    if (!solidAt(block)) {
        const auto profile = empty();
        logRay("unknown-nonsolid", resolvedId, profile);
        return profile;
    }
    const auto profile = fallback();
    logRay(resolvedId.empty() ? "unknown-fallback" : "unmapped-fallback",
           resolvedId, profile);
    return profile;
}

float BedrockBlockWorld::reflectivity(spr::BlockPos block) const noexcept {
    return acousticsAt(block).reflectivity;
}

bool BedrockBlockWorld::water(spr::BlockPos block) const noexcept {
    // Only report wet when the verified identity lookup maps the voxel to a fluid profile.
    // acousticsAt() returns a dry zero profile for air and unknown non-solid voxels.
    return acousticsAt(block).fluid;
}

float BedrockBlockWorld::occlusion(spr::BlockPos block) const noexcept {
    // IBlockWorld::occlusion is required by the evaluator. It now routes through the
    // material table rather than returning a bare 1.0 for anything solid, so a
    // non-occluding block (vine, crop, chain) reads as 0 once materials are known.
    return materialOcclusion(block);
}

float BedrockBlockWorld::materialOcclusion(spr::BlockPos block) const noexcept {
    return acousticsAt(block).absorption;
}

bool BedrockBlockWorld::sturdyFace(spr::BlockPos block,
                                   spr::Vec3 outwardNormal) const noexcept {
    if (solidAt(block)) return true;
    // Closed doors and trapdoors are structural. solidAt cannot see panels -
    // they are non-solid voxels - so a closed trapdoor lid over a floor hole
    // read as "not sturdy" and the room/roof logic treated the hole as open
    // air ("trapdoor won't trap the sound"); the evaluator's non-sturdy leak
    // factor had the same blind spot. Door identities only, and only while
    // the audited shape provider is bound (solid-only mode keeps the exact
    // previous answer). The face-fill rule mirrors doorFaceSeals: some box
    // must span both axes perpendicular to the struck face - a closed panel
    // does, an open panel's thin edge does not. An unreadable door panel
    // fails sturdy (unknown must not become transparent); a verified-empty
    // cell is not sturdy (no material to be a wall).
    const auto fn = shapeFunction_.load(std::memory_order_acquire);
    const auto identity = identityFunction_.load(std::memory_order_acquire);
    void* region = region_.load(std::memory_order_acquire);
    if (!fn || !identity || !region || !onGameThread() ||
        !validBlockPosition(block)) {
        return false;
    }
    alignas(4) const std::int32_t position[3] = {block.x, block.y, block.z};
    char identifier[64] = {};
    if (!identity(region, position, identifier, sizeof(identifier))) return false;
    const auto* terminator = static_cast<const char*>(
        std::memchr(identifier, '\0', sizeof(identifier)));
    if (!terminator || terminator == identifier) return false;
    const std::string_view resolvedId(identifier,
                                      static_cast<std::size_t>(
                                          terminator - identifier));
    if (!spr::doorBlockId(resolvedId)) return false;
    std::array<spr::VoxelBox, 8> boxes{};
    std::size_t count = 0;
    if (!fetchShapeBoxes(region, position, boxes.data(), boxes.size(), &count)) {
        return true; // door known, shape unreadable: fail sturdy (doorFaceSeals rule)
    }
    if (count == 0) return false; // verified empty: no material
    if (count > boxes.size()) return true;
    const auto valid = [](double lo, double hi) noexcept {
        return std::isfinite(lo) && std::isfinite(hi) && lo >= 0 && hi <= 1 &&
               lo < hi;
    };
    const auto fills = [](double lo, double hi) noexcept {
        return lo <= 1.0e-4 && hi >= 1.0 - 1.0e-4;
    };
    const double ax = std::abs(outwardNormal.x);
    const double ay = std::abs(outwardNormal.y);
    const double az = std::abs(outwardNormal.z);
    for (std::size_t i = 0; i < count; ++i) {
        const spr::VoxelBox& b = boxes[i];
        if (!valid(b.min.x, b.max.x) || !valid(b.min.y, b.max.y) ||
            !valid(b.min.z, b.max.z)) {
            return true; // corrupt collector output: fail sturdy
        }
        bool spans = false;
        if (ax >= ay && ax >= az) {
            spans = fills(b.min.y, b.max.y) && fills(b.min.z, b.max.z);
        } else if (ay >= az) {
            spans = fills(b.min.x, b.max.x) && fills(b.min.z, b.max.z);
        } else {
            spans = fills(b.min.x, b.max.x) && fills(b.min.y, b.max.y);
        }
        if (spans) return true;
    }
    return false;
}

} // namespace sprbedrock::bedrock
