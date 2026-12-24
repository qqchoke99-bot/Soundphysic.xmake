// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "bedrock/BedrockRuntime.hpp"
#include "audio/FmodSourceTap.hpp"
#include "audio/FmodMasterEfxBridge.hpp"
#include "audio/FmodChannelTap.hpp"
#include "audio/PushSourceRenderer.hpp"
#include "audio/FmodLookup.hpp"
#include "audio/FmodSourceOcclusion.hpp"
#include "audio/HrtfSpatializer.hpp"
#include "bedrock/FeatureState.hpp"
#include "bedrock/ShapeProviderStats.hpp"

#include "bedrock/Arm64Prologue.hpp"
#include "bedrock/InlineHook.hpp"
#include "bedrock/SignatureResolver.hpp"
#include "spr/EnvironmentRaycaster.hpp"
#include "spr/BlockShapeBoxes.hpp"
#include "spr/RoomModes.hpp"
#include "spr/SppRoomMeasurement.hpp"
#include "spr/SoundVisualization.hpp"
#include "spr/WetOcclusion.hpp"
#include "spr/SourceReflectionMix.hpp"
#include "bedrock/GamePosition.hpp"
#include "spzr/DiagLog.hpp"
#include "spzr/Log.hpp"
#include "spzr/SafeRead.hpp"
#if defined(SPZR_NEWER_SUPPORT)
#include "BedrockNewerSupport.hpp"
#include "spzr/Version.hpp"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>

namespace sprbedrock::bedrock {
namespace {
// Current room acoustic result, published to per-source slots each update.
static spr::AcousticResult g_publishedRoomAcoustics{};

// Accessibility sound visualization: positioned, audible channels gathered for
// the next dot trace (~5 Hz). Fixed capacity, no allocation; the visitor below
// fills it from FmodChannelTap::forEachActiveChannel.
constexpr unsigned kVizMaxGatheredSources = 8;
struct VizGather {
    spr::Vec3 listener{};
    spr::SoundVizSource sources[kVizMaxGatheredSources];
    unsigned count = 0;
};
VizGather g_vizGather{};

void collectVizChannel(void* channel) noexcept {
    if (channel == nullptr || g_vizGather.count >= kVizMaxGatheredSources) return;
    float x = 0.0f, y = 0.0f, z = 0.0f;
    if (!audio::FmodSourceTap::findChannelPosition(channel, x, y, z)) return;
    const spr::Vec3 pos{x, y, z};
    const double distance = (pos - g_vizGather.listener).length();
    if (!std::isfinite(distance) || distance > 48.0) return;
    float gain = 1.0f, cutoff = 1.0f;
    audio::FmodSourceOcclusion::channelOcclusion(channel, gain, cutoff);
    if (!(gain > 0.001f)) return; // inaudible: no dot
    char name[96]{};
    const bool named =
        audio::FmodSourceTap::findChannelSoundName(channel, name, sizeof(name));
    spr::SoundVizSource src;
    src.position = pos;
    const float distanceFactor =
        1.0f - 0.75f * std::min(static_cast<float>(distance) / 48.0f, 1.0f);
    src.loudness = std::clamp(gain * distanceFactor, 0.05f, 1.0f);
    src.soundClass = named ? spr::classifySoundName(name) : spr::kSoundVizGeneric;
    g_vizGather.sources[g_vizGather.count++] = src;
}

void publishHrtfPose(void* channel, std::uint32_t tapId) noexcept {
    if (channel == nullptr || tapId == 0) return;
    // Keep the HRTF source/listener pose fresh independently of the slower 500 ms
    // room-acoustics measurement cadence.
    audio::FmodChannelKinematics source{};
    const auto listener = audio::FmodSourceTap::listenerPose();
    audio::hrtf::RelativePosition relative{};
    float minDistance = 1.0f;
    float maxDistance = 1.0e7f;
    // Match this channel's FMOD near/far attenuation bounds. If the optional wrapper
    // cannot be resolved, retain the previous conservative OpenAL defaults.
    audio::FmodSourceTap::channel3DMinMaxDistance(channel, minDistance, maxDistance);
    const bool routable = audio::FmodSourceTap::findChannelKinematics(channel, source) &&
        audio::hrtf::toListenerSpace(listener, source.x, source.y, source.z, relative) &&
        audio::PushSourceRenderer::publishChannelHrtfPosition(
            tapId, relative.x, relative.y, relative.z, minDistance, maxDistance);
    if (!routable) audio::PushSourceRenderer::clearChannelHrtfPosition(tapId);
    audio::FmodChannelTap::setHrtfRoutable(channel, routable);
}

void publishHrtfPoseToChannel(void* channel) noexcept {
    publishHrtfPose(channel, audio::FmodChannelTap::tapIdForChannel(channel));
}

// Visitor for FmodChannelTap::forEachActiveChannel: hands the current room acoustic
// result to every live tapped channel's renderer slot.
void publishRoomToChannel(void* channel) noexcept {
    const std::uint32_t tapId = audio::FmodChannelTap::tapIdForChannel(channel);
    if (tapId == 0) return;
    float gain = 1.0f, cutoff = 1.0f;
    audio::FmodSourceOcclusion::channelOcclusion(channel, gain, cutoff);
    auto wet = spr::occludeWetSends(g_publishedRoomAcoustics, gain, cutoff);
    spr::SourceReflectionPaths reflection{};
    if (audio::FmodSourceOcclusion::channelReflection(channel, reflection))
        wet = spr::applySourceReflectionMix(wet, reflection);
    audio::PushSourceRenderer::publishChannelAcoustics(tapId, wet);
    publishHrtfPose(channel, tapId);
}

#if defined(SPZR_NEWER_SUPPORT)
// 1.26.60 / 1.26.62+: `virtual bool ClientInstance::update(bool isInitFinished,
// bool allowGameUpdate)`. Exact AAPCS64 forwarding of (x0, x1, x2) and the full
// 64-bit x0 return value, so the game's `bool` result in `w0` is never truncated
// or rewritten and `allowGameUpdate` in `w2` survives the detour.
using ClientUpdateFn = std::uint64_t (*)(void* self, std::uint64_t isInitFinished,
                                         std::uint64_t allowGameUpdate,
                                         std::uint64_t extra3, std::uint64_t extra4);
#else
using ClientUpdateFn = void* (*)(void* self, bool value);
#endif
using VtableGetterFn = void* (*)(void* self);
using SolidFn = BedrockBlockWorld::SolidFn;
#if defined(SPZR_NEWER_SUPPORT)
using BlockGetterFn = const void* (*)(void* region, const std::int32_t* blockPosition);
#endif

constexpr double kWorldLimit = 30'000'000.0;

#if defined(SPZR_NEWER_SUPPORT)
#if defined(SPZR_TARGET_2670)
constexpr const char* kRuntimeTargetLabel = "1.26.70 (experimental)";
#else
constexpr const char* kRuntimeTargetLabel = "1.26.60+ (Newer Support)";
#endif
constexpr std::size_t kClientInstanceGetRegionSlot = newer2660::kDefaultGetRegionSlot;           // 30
constexpr std::size_t kClientInstanceGetLocalPlayerSlot = newer2660::kDefaultGetLocalPlayerSlot; // 31
#if defined(SPZR_TARGET_2670)
constexpr std::size_t kActorStateVectorComponentOffset = 0; // require live vtable detection
#else
constexpr std::size_t kActorStateVectorComponentOffset =
    newer2660::kDefaultActorStateVectorOffset; // 0x228
#endif
constexpr const char* const* kClientUpdatePatterns = newer2660::kClientUpdatePatterns;
constexpr std::size_t kClientUpdatePatternCount = newer2660::kClientUpdatePatternCount;
#else
constexpr const char* kRuntimeTargetLabel = "1.26.52";
constexpr std::size_t kClientInstanceGetRegionSlot = 31;
constexpr std::size_t kClientInstanceGetLocalPlayerSlot = 32;
constexpr std::size_t kActorStateVectorComponentOffset = 0x208;

// Uniquely verified against Bedrock 1.26.52.x AArch64 libminecraftpe.so.
// Ordered from LONGEST store-pair prefix (7) to SHORTEST (5) so a 6-pair
// pattern can never suffix-match one instruction inside a 7-pair prologue,
// and followed by arm64::normalizeFunctionEntry() to rewind over any leading
// SUB SP / SIMD STP / PACIASP to the true function entry.
constexpr const char* kClientUpdatePatterns[] = {
    // 7 store pairs (checked first so 6-pair never matches at +4)
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 59 D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
    // 6 store pairs (primary 1.26.52.x)
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 59 D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
    // 5 store pairs
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 59 D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
};
constexpr std::size_t kClientUpdatePatternCount =
    sizeof(kClientUpdatePatterns) / sizeof(kClientUpdatePatterns[0]);

// ClientInstance::getLocalPlayer (unique in 1.26.52.x; falls back to vtable slot 32).
constexpr const char* kGetLocalPlayerPattern =
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 53 D0 3B D5 E8 03 00 AA "
    "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? 95 ? ? ? 91 ? ? ? 95 "
    "? ? ? 36 ? ? ? 91 ? ? ? 52 ? ? ? 94";

// BlockSource::isSolidBlockingBlock (unique in 1.26.52.x).
constexpr const char* kBlockSolidPattern =
    "? ? ? F9 ? ? ? B9 ? ? ? 29 ? ? ? F9 E1 03 08 2A";
#endif

std::atomic<BedrockRuntime*> g_runtime{nullptr};
// Static-lifetime raw pointer so both the inline hook and pl::memory::hook can
// publish/chain the original entry point atomically before code is executed.
void* g_originalUpdateRaw = nullptr;
std::atomic<void*> g_updateTarget{nullptr};
std::atomic<VtableGetterFn> g_getLocalPlayerFn{nullptr};
#if defined(SPZR_NEWER_SUPPORT)
std::atomic<VtableGetterFn> g_getRegionFn{nullptr};
std::atomic<std::size_t> g_blockSolidVtableSlot{newer2660::kDefaultBlockSolidVtableSlot};
std::atomic<BlockGetterFn> g_blockGetterFn{nullptr};
std::atomic<bool> g_blockIdentityEnabled{false};
std::atomic<bool> g_blockIdentityFailureLogged{false};
// Collision-shape provider state (exact 1.26.62 build only). The buffer
// release stub is the game's own operator-delete GOT entry: shape vectors are
// allocated and grown by the game and must never be freed by this library.
using ShapesBufferFreeFn = void (*)(void* buffer);
std::atomic<bool> g_blockShapeEnabled{false};
std::atomic<ShapesBufferFreeFn> g_shapesBufferFreeFn{nullptr};
// Cached read-only vtable inspections (game-thread only, reset on unhook).
void** g_checkedClientVtable = nullptr;
newer2660::ClientSlotBinding g_clientSlots{};
void** g_checkedActorVtable = nullptr;
std::size_t g_resolvedActorStateVectorOffset = kActorStateVectorComponentOffset;
#endif
std::atomic<SolidFn> g_solidFunction{nullptr};
std::atomic<bool> g_fmodTapFailureLogged{false};

bool safeRead(const void* remote, void* local, std::size_t bytes,
              std::size_t alignment = 1) noexcept {
    return spzr::mem::safeRead(remote, local, bytes, alignment);
}

template <typename T>
bool safeValue(const void* remote, T& out) noexcept {
    return spzr::mem::safeReadValue<T>(remote, out);
}

template <typename T>
bool safeField(const void* base, std::size_t offset, T& out) noexcept {
    return spzr::mem::safeReadField<T>(base, offset, out);
}

#if defined(SPZR_NEWER_SUPPORT)
// Experimental 1.26.62 identity reader. The target binary confirms BlockSource
// getBlock at slot 2 and Block::isSolidBlockingBlock loads Block::mBlockType at
// +0x68. The device log showed an SSO string beginning at BlockType+0xd0 (0x1a
// followed by "minecraft:..."), while the earlier +0xe8 guess read zeroes. Try the
// observed candidate first, then +0xe8 and speculative split fields; every candidate
// must parse as a canonical ID. Keep this path behind the exact 1.26.62 update RVA
// and exact getBlock function address. Failure remains unknown/fallback.
constexpr std::uintptr_t kBlockGetRva2662 = 0x10371934u;
constexpr std::size_t kBlockTypePointerOffset2662 = 0x68;
constexpr std::size_t kBlockTypeObservedNameOffset2662 = 0xd0;
constexpr std::size_t kBlockTypeNameStringOffset2662 = 0xe8;

bool copyBlockIdentity2662(void* region, const std::int32_t* position,
                           char* out, std::size_t outCapacity) noexcept {
    if (out && outCapacity) out[0] = '\0';
    if (!g_blockIdentityEnabled.load(std::memory_order_acquire)) return false;
    void* blockType = nullptr;
    const auto logFailure = [&](const char* stage, const std::uint8_t* raw) noexcept {
        if (g_blockIdentityFailureLogged.exchange(true, std::memory_order_acq_rel)) return;
        if (raw) {
            char bytes[49]{};
            for (std::size_t i = 0; i < 24; ++i) {
                std::snprintf(bytes + i * 2, sizeof(bytes) - i * 2, "%02x", raw[i]);
            }
            SPZR_LOGW("BAR identity reader failed stage={} pos=({},{},{}) type={} string24={} "
                      "(safe fallback)", stage, position ? position[0] : 0,
                      position ? position[1] : 0, position ? position[2] : 0,
                      blockType, bytes);
            if (blockType) {
                constexpr std::size_t offsets[] = {0x08, 0x98, 0xc0, 0xd0, 0xe8, 0x110};
                constexpr const char* labels[] = {"description", "rawName", "namespace", "observedName", "fullName", "preFlattening"};
                for (std::size_t field = 0; field < std::size(offsets); ++field) {
                    std::uint8_t probe[24]{};
                    char probeHex[49]{};
                    const auto address = reinterpret_cast<std::uintptr_t>(blockType) + offsets[field];
                    const bool readable = address >= reinterpret_cast<std::uintptr_t>(blockType) &&
                        safeRead(reinterpret_cast<const void*>(address), probe, sizeof(probe), alignof(void*));
                    if (readable) {
                        for (std::size_t i = 0; i < sizeof(probe); ++i)
                            std::snprintf(probeHex + i * 2, sizeof(probeHex) - i * 2, "%02x", probe[i]);
                    } else {
                        std::snprintf(probeHex, sizeof(probeHex), "unreadable");
                    }
                    SPZR_LOGW("BAR BlockType field probe {}+0x{:x}={}", labels[field], offsets[field], probeHex);
                }
            }
        } else {
            SPZR_LOGW("BAR identity reader failed stage={} pos=({},{},{}) (safe fallback)",
                      stage, position ? position[0] : 0, position ? position[1] : 0,
                      position ? position[2] : 0);
        }
    };
    const auto fail = [&](const char* stage) noexcept {
        logFailure(stage, nullptr);
        if (out && outCapacity) out[0] = '\0';
        return false;
    };
    const auto failRaw = [&](const char* stage, const std::uint8_t* raw) noexcept {
        logFailure(stage, raw);
        if (out && outCapacity) out[0] = '\0';
        return false;
    };

    if (!region || !position || !out || outCapacity < 2) return fail("invalid arguments");
    const BlockGetterFn getter = g_blockGetterFn.load(std::memory_order_acquire);
    if (!getter) return fail("getBlock pointer unavailable");
    const void* block = getter(region, position); // Block const& is returned in x0.
    if (!spzr::mem::plausibleUserRange(
            block, kBlockTypePointerOffset2662 + sizeof(void*), alignof(void*))) {
        return fail("getBlock returned implausible Block");
    }

    if (!safeField(block, kBlockTypePointerOffset2662, blockType))
        return fail("Block::mBlockType read failed");
    if (!spzr::mem::plausibleUserRange(
            blockType, kBlockTypeNameStringOffset2662 + 24, alignof(void*))) {
        return fail("Block::mBlockType pointer implausible");
    }

    struct CachedIdentity { const void* type; char id[128]; };
    static std::array<CachedIdentity, 96> cache{};
    static std::size_t replacement = 0;
    for (const auto& entry : cache) {
        if (entry.type != blockType || entry.id[0] == '\0') continue;
        const std::size_t cachedLength = std::strlen(entry.id);
        if (cachedLength >= outCapacity) return fail("cached identifier exceeds buffer");
        std::memcpy(out, entry.id, cachedLength + 1);
        return true;
    }

    // Read strings as raw libc++ object bytes; never call std::string methods on a
    // target address. The live probe exposes an SSO-shaped canonical ID at +0xd0;
    // attempt that observation first. Keep +0xe8 and split-name candidates as guarded
    // fallbacks, since their layout interpretation is not established.
    auto readRemoteString = [&](std::size_t fieldOffset, char* dest, std::size_t capacity,
                                std::uint8_t rawObject[24]) noexcept -> bool {
        if (!dest || capacity < 2) return false;
        dest[0] = '\0';
        const auto typeAddress = reinterpret_cast<std::uintptr_t>(blockType);
        const auto address = typeAddress + fieldOffset;
        if (address < typeAddress ||
            !safeRead(reinterpret_cast<const void*>(address), rawObject, 24, alignof(void*))) {
            return false;
        }

        std::size_t stringLength = 0;
        if ((rawObject[0] & 1u) == 0u) {
            // libc++ short-string representation: byte-zero length tag, bytes at +1.
            stringLength = rawObject[0] >> 1u;
            if (stringLength == 0 || stringLength > 23 || stringLength >= capacity) return false;
            std::memcpy(dest, rawObject + 1, stringLength);
        } else {
            // libc++ long-string representation used by the candidate Android ABI.
            std::uint64_t remoteLength = 0;
            const char* remoteData = nullptr;
            std::memcpy(&remoteLength, rawObject + 8, sizeof(remoteLength));
            std::memcpy(&remoteData, rawObject + 16, sizeof(remoteData));
            if (remoteLength == 0 || remoteLength > 127 || remoteLength >= capacity ||
                !spzr::mem::plausibleUserRange(
                    remoteData, static_cast<std::size_t>(remoteLength)) ||
                !safeRead(remoteData, dest, static_cast<std::size_t>(remoteLength))) {
                return false;
            }
            stringLength = static_cast<std::size_t>(remoteLength);
        }
        dest[stringLength] = '\0';
        return true;
    };
    const auto validPart = [](std::string_view part) noexcept {
        if (part.empty()) return false;
        for (char c : part) {
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
                  c == '-' || c == '.' || c == '/')) return false;
        }
        return true;
    };
    const auto validIdentifier = [&](std::string_view id) noexcept {
        const std::size_t colon = id.find(':');
        return colon != std::string_view::npos &&
               id.find(':', colon + 1) == std::string_view::npos &&
               validPart(id.substr(0, colon)) && validPart(id.substr(colon + 1));
    };

    std::uint8_t observedNameRaw[24]{};
    std::uint8_t fullNameRaw[24]{};
    std::size_t length = 0;
    bool resolved = readRemoteString(kBlockTypeObservedNameOffset2662, out, outCapacity,
                                     observedNameRaw);
    if (resolved) {
        length = std::strlen(out);
        resolved = validIdentifier(std::string_view(out, length));
    }
    if (!resolved) {
        resolved = readRemoteString(kBlockTypeNameStringOffset2662, out, outCapacity,
                                    fullNameRaw);
        if (resolved) {
            length = std::strlen(out);
            resolved = validIdentifier(std::string_view(out, length));
        }
    }

    std::uint8_t rawNameRaw[24]{};
    std::uint8_t namespaceRaw[24]{};
    if (!resolved) {
        std::array<char, 64> rawName{};
        std::array<char, 64> namespaceName{};
        const bool haveRawName = readRemoteString(0x98, rawName.data(), rawName.size(), rawNameRaw);
        const bool haveNamespace = readRemoteString(0xc0, namespaceName.data(),
                                                    namespaceName.size(), namespaceRaw);
        if (haveRawName && haveNamespace) {
            const std::string_view namePart(rawName.data());
            const std::string_view namespacePart(namespaceName.data());
            if (validPart(namePart) && validPart(namespacePart) &&
                namespacePart.size() + 1 + namePart.size() < outCapacity) {
                length = namespacePart.size();
                std::memcpy(out, namespacePart.data(), length);
                out[length++] = ':';
                std::memcpy(out + length, namePart.data(), namePart.size());
                length += namePart.size();
                out[length] = '\0';
                resolved = validIdentifier(std::string_view(out, length));
            }
        }
    }
    if (!resolved) return failRaw("observed +0xd0/+0xe8 and split fields unresolved", observedNameRaw);

    const std::string_view id(out, length);
    if (id.starts_with("minecraft:")) {
        auto& entry = cache[replacement++ % cache.size()];
        entry.type = blockType;
        std::memcpy(entry.id, out, length + 1);
    }
    return true;
}

// Cheap Block::mBlockType reader for the air short-circuit: one getBlock plus
// one audited field load - no collector, no string. Shares the exact-1.26.62
// gate, getBlock pointer and +0x68 offset with the identity reader above.
bool copyBlockTypePtr2662(void* region, const std::int32_t* position,
                          void** outType) noexcept {
    if (!outType) return false;
    *outType = nullptr;
    if (!g_blockIdentityEnabled.load(std::memory_order_acquire)) return false;
    const BlockGetterFn getter = g_blockGetterFn.load(std::memory_order_acquire);
    if (!getter || !region || !position) return false;
    const void* block = getter(region, position);
    if (!spzr::mem::plausibleUserRange(
            block, kBlockTypePointerOffset2662 + sizeof(void*), alignof(void*))) {
        return false;
    }
    const void* type = nullptr;
    if (!safeField(block, kBlockTypePointerOffset2662, type) || !type) return false;
    *outType = const_cast<void*>(type);
    return true;
}

// Collision-shape provider for the audited 1.26.62 build. Static derivation:
// the BlockSource shape gatherer (vtable slot 22 impl at RVA 0x1037767c)
// dispatches its per-block collector through the audited shim at 0x109f6524,
// which loads BlockLegacy from Block+0x68 (the identity reader's audited
// field) and tail-calls BlockLegacy vtable slot 6 (+0x30) with register args
// (legacy, block, region, position, aabb, outVector, ctx). outVector is a
// libc++ vector of 24-byte world-space AABBs {min[3], max[3]} that the
// collector clips to the query AABB; both the gatherer and the collector's
// own growth path release buffers with the operator-delete GOT stub at RVA
// 0x135d3df0 (disassembled in both call sites), so this library must free
// with the same stub and never with its own allocator. Every pointer is
// re-validated at call time; anything unreadable returns false (unknown) and
// the solid-cube fallback keeps working. Gated on the exact 1.26.62 update
// RVA, the exact getBlock address, and the free-stub resolve.
constexpr std::size_t kShapeBlockLegacyOffset2662 = kBlockTypePointerOffset2662; // 0x68
constexpr std::size_t kShapeCollectorVtableSlot2662 = 6; // vtable offset 0x30
constexpr std::uintptr_t kShapesBufferFreeRva2662 = 0x135d3df0u;
constexpr std::size_t kShapeMaxCollectorBoxes2662 = 4096;

using ShapeCollectorFn = void (*)(void* blockLegacy, const void* block, void* region,
                                  const std::int32_t* position, const float* aabb,
                                  void* outVector, void* ctx);

bool copyBlockShape2662(void* region, const std::int32_t* position,
                        spr::VoxelBox* boxes, std::size_t capacity,
                        std::size_t* count) noexcept {
    namespace stats = shapestats;
    stats::calls.fetch_add(1, std::memory_order_relaxed);
    if (count) *count = 0;
    // Every rejection records its stage; the first failure per stage logs the
    // position once so a device log pinpoints where validation breaks without
    // flooding logcat (at most seven lines per session).
    const auto fail = [&](stats::Stage stage) noexcept {
        const auto idx = static_cast<std::size_t>(stage);
        stats::stageFails[idx].fetch_add(1, std::memory_order_relaxed);
        const std::uint32_t bit = 1u << idx;
        if ((stats::loggedStages.fetch_or(bit, std::memory_order_acq_rel) & bit) == 0) {
            SPZR_LOGW("collision-shape provider: first '{}' failure at pos=({},{},{}) "
                      "(this cell falls back to a solid cube)",
                      stats::kStageNames[idx],
                      position ? position[0] : 0, position ? position[1] : 0,
                      position ? position[2] : 0);
        }
        return false;
    };
    if (!region || !position || !boxes || !count || capacity == 0) {
        return fail(stats::Stage::Gate);
    }
    if (!g_blockShapeEnabled.load(std::memory_order_acquire)) return fail(stats::Stage::Gate);
    const BlockGetterFn getter = g_blockGetterFn.load(std::memory_order_acquire);
    const ShapesBufferFreeFn release = g_shapesBufferFreeFn.load(std::memory_order_acquire);
    if (!getter || !release) return fail(stats::Stage::Gate);

    const void* block = getter(region, position); // Block const& in x0 (audited slot 2)
    if (!spzr::mem::plausibleUserRange(
            block, kShapeBlockLegacyOffset2662 + sizeof(void*), alignof(void*))) {
        return fail(stats::Stage::Getter); // unloaded or unknown cell → fallback
    }
    void* blockLegacy = nullptr;
    if (!safeField(block, kShapeBlockLegacyOffset2662, blockLegacy) ||
        !spzr::mem::plausibleUserRange(
            blockLegacy, (kShapeCollectorVtableSlot2662 + 1) * sizeof(void*),
            alignof(void*))) {
        return fail(stats::Stage::Legacy);
    }
    void** legacyVtable = nullptr;
    void* collectorRaw = nullptr;
    if (!safeValue(blockLegacy, legacyVtable) ||
        !spzr::mem::plausibleUserRange(
            legacyVtable, (kShapeCollectorVtableSlot2662 + 1) * sizeof(void*),
            alignof(void*))) {
        return fail(stats::Stage::Vtable);
    }
    if (!safeValue(legacyVtable + kShapeCollectorVtableSlot2662, collectorRaw) ||
        !spzr::mem::plausibleCodePointer(collectorRaw)) {
        return fail(stats::Stage::Collector);
    }

    const double cellOrigin[3] = {static_cast<double>(position[0]),
                                  static_cast<double>(position[1]),
                                  static_cast<double>(position[2])};
    const float queryBox[6] = {
        static_cast<float>(cellOrigin[0]), static_cast<float>(cellOrigin[1]),
        static_cast<float>(cellOrigin[2]), static_cast<float>(cellOrigin[0] + 1.0),
        static_cast<float>(cellOrigin[1] + 1.0), static_cast<float>(cellOrigin[2] + 1.0)};

    // Null-start vector, exactly like the game's own callers: the collector
    // allocates the first buffer with the game allocator (air pushes nothing
    // and never allocates), growth pairs with the same delete stub, and the
    // final buffer is released below through the audited stub.
    void* shapeVector[3] = {};
    const auto collect = reinterpret_cast<ShapeCollectorFn>(collectorRaw);
    collect(blockLegacy, block, region, position, queryBox, shapeVector, nullptr);

    const auto* begin = static_cast<const unsigned char*>(shapeVector[0]);
    const auto* end = static_cast<const unsigned char*>(shapeVector[1]);
    stats::Stage failure = stats::Stage::Count_; // Count_ = no failure recorded
    if (begin != end) {
        if (!begin || !end || end < begin) {
            failure = stats::Stage::Vector;
        } else {
            const auto bytes = static_cast<std::size_t>(end - begin);
            if (bytes % 24 != 0 || bytes / 24 > kShapeMaxCollectorBoxes2662) {
                failure = stats::Stage::Vector;
            } else if (!spr::clipWorldShapeBoxes(begin, bytes / 24, cellOrigin,
                                                 boxes, capacity, count)) {
                failure = stats::Stage::Clip;
            }
        }
    }
    if (shapeVector[0]) release(shapeVector[0]); // audited game delete stub
    if (failure != stats::Stage::Count_) {
        if (count) *count = 0;
        return fail(failure);
    }
    stats::ok.fetch_add(1, std::memory_order_relaxed);
    const std::size_t boxesFound = count ? *count : 0;
    if (boxesFound == 0) {
        stats::empty.fetch_add(1, std::memory_order_relaxed);
    } else if (boxesFound < capacity) {
        // Every solid voxel also returns a single box (the full cube), so count
        // those separately: the partial log must carry only real door/slab/stair
        // geometry or it drowns in stone. Bounds are cell-local [0,1]: a closed
        // door is thin across the passage, an open door is thin along the hinge
        // edge - printing them makes open vs closed shape state visible on device.
        const spr::VoxelBox& first = boxes[0];
        const bool fullCube = boxesFound == 1 &&
            first.min.x <= 1.0e-4f && first.min.y <= 1.0e-4f &&
            first.min.z <= 1.0e-4f &&
            first.max.x >= 1.0f - 1.0e-4f && first.max.y >= 1.0f - 1.0e-4f &&
            first.max.z >= 1.0f - 1.0e-4f;
        if (fullCube) {
            stats::full.fetch_add(1, std::memory_order_relaxed);
        } else {
            stats::partial.fetch_add(1, std::memory_order_relaxed);
            if (stats::partial.load(std::memory_order_relaxed) <= 12) {
                SPZR_LOGI("collision-shape provider: partial shape at pos=({},{},{}) "
                          "boxes={} bounds=({:.2f},{:.2f},{:.2f})..({:.2f},{:.2f},{:.2f}) "
                          "(door/slab/stair geometry flowing)",
                          position[0], position[1], position[2], boxesFound,
                          first.min.x, first.min.y, first.min.z,
                          first.max.x, first.max.y, first.max.z);
            }
        }
    }
    return true;
}
#endif

bool validObjectInstance(const void* instance, void**& vtableOut) noexcept {
    vtableOut = nullptr;
    if (!safeValue(instance, vtableOut)) return false;
    return spzr::mem::plausibleUserRange(vtableOut, sizeof(void*), alignof(void*));
}

void* virtualCall0(void* instance, std::size_t slot) noexcept {
    void** table = nullptr;
    if (!validObjectInstance(instance, table)) return nullptr;
    void* rawFn = nullptr;
    if (!safeValue(table + slot, rawFn)) return nullptr;
    if (!spzr::mem::plausibleCodePointer(rawFn)) return nullptr;
    return reinterpret_cast<VtableGetterFn>(rawFn)(instance);
}

void* queryLocalPlayer(void* client) noexcept {
    void** table = nullptr;
    if (!validObjectInstance(client, table)) return nullptr;
    if (const VtableGetterFn direct = g_getLocalPlayerFn.load(std::memory_order_acquire)) {
        return direct(client);
    }
#if defined(SPZR_NEWER_SUPPORT)
    if (table != g_checkedClientVtable) {
        g_checkedClientVtable = table;
        const auto regAddr = reinterpret_cast<std::uintptr_t>(
            g_getRegionFn.load(std::memory_order_acquire));
        const auto plrAddr = reinterpret_cast<std::uintptr_t>(
            g_getLocalPlayerFn.load(std::memory_order_acquire));
        g_clientSlots = newer2660::resolveClientVtablePair(
            regAddr, plrAddr,
            [&](std::size_t slot, std::uintptr_t& out) noexcept {
                void* p = nullptr;
                if (!safeValue(table + slot, p)) return false;
                out = spzr::mem::untagPointer(p);
                return true;
            },
            [](std::uintptr_t addr, std::uint32_t& word) noexcept {
                return safeValue(reinterpret_cast<const void*>(addr), word);
            },
            [](std::uintptr_t addr) noexcept {
                return spzr::mem::plausibleCodePointer(reinterpret_cast<const void*>(addr));
            });
        SPZR_LOGI("Newer Support ClientInstance vtable verified: regionSlot={} (safe={}), "
                  "playerSlot={} (safe={}), shifted={}",
                  g_clientSlots.regionSlot, g_clientSlots.regionSlotSafe,
                  g_clientSlots.playerSlot, g_clientSlots.playerSlotSafe,
                  g_clientSlots.shiftedFromDefault);
    }
    if (!g_clientSlots.playerSlotSafe) return nullptr;
    void* rawFn = nullptr;
    if (!safeValue(table + g_clientSlots.playerSlot, rawFn)) return nullptr;
    if (!spzr::mem::plausibleCodePointer(rawFn)) return nullptr;
    return reinterpret_cast<VtableGetterFn>(rawFn)(client);
#else
    void* rawFn = nullptr;
    if (!safeValue(table + kClientInstanceGetLocalPlayerSlot, rawFn)) return nullptr;
    if (!spzr::mem::plausibleCodePointer(rawFn)) return nullptr;
    return reinterpret_cast<VtableGetterFn>(rawFn)(client);
#endif
}

#if defined(SPZR_NEWER_SUPPORT)
void* queryRegion2660(void* client, void* player) noexcept {
    if (client == nullptr || player == nullptr) return nullptr;
    void** table = nullptr;
    if (!validObjectInstance(client, table)) return nullptr;

    void* region = nullptr;
    if (const VtableGetterFn direct = g_getRegionFn.load(std::memory_order_acquire)) {
        region = direct(client);
    } else {
        if (table != g_checkedClientVtable) {
            g_checkedClientVtable = table;
            const auto regAddr = reinterpret_cast<std::uintptr_t>(
                g_getRegionFn.load(std::memory_order_acquire));
            const auto plrAddr = reinterpret_cast<std::uintptr_t>(
                g_getLocalPlayerFn.load(std::memory_order_acquire));
            g_clientSlots = newer2660::resolveClientVtablePair(
                regAddr, plrAddr,
                [&](std::size_t slot, std::uintptr_t& out) noexcept {
                    void* p = nullptr;
                    if (!safeValue(table + slot, p)) return false;
                    out = spzr::mem::untagPointer(p);
                    return true;
                },
                [](std::uintptr_t addr, std::uint32_t& word) noexcept {
                    return safeValue(reinterpret_cast<const void*>(addr), word);
                },
                [](std::uintptr_t addr) noexcept {
                    return spzr::mem::plausibleCodePointer(reinterpret_cast<const void*>(addr));
                });
            SPZR_LOGI("Newer Support ClientInstance vtable verified: regionSlot={} (safe={}), "
                      "playerSlot={} (safe={}), shifted={}",
                      g_clientSlots.regionSlot, g_clientSlots.regionSlotSafe,
                      g_clientSlots.playerSlot, g_clientSlots.playerSlotSafe,
                      g_clientSlots.shiftedFromDefault);
        }
        if (!g_clientSlots.regionSlotSafe) return nullptr;
        region = virtualCall0(client, g_clientSlots.regionSlot);
    }

    if (region == nullptr) return nullptr;
    const std::size_t solidSlot = g_blockSolidVtableSlot.load(std::memory_order_acquire);
    const bool valid = newer2660::validateRegionForBlockSolid(
        region, player, client, solidSlot,
        [](std::uintptr_t addr, std::uintptr_t& out) noexcept {
            void* p = nullptr;
            if (!safeValue(reinterpret_cast<const void*>(addr), p)) return false;
            out = reinterpret_cast<std::uintptr_t>(p);
            return true;
        },
        [](std::uintptr_t addr) noexcept {
            return spzr::mem::plausibleCodePointer(reinterpret_cast<const void*>(addr));
        });
    if (!valid) {
        g_blockGetterFn.store(nullptr, std::memory_order_release);
        return nullptr;
    }

    if (g_blockIdentityEnabled.load(std::memory_order_acquire)) {
        void** regionVtable = nullptr;
        void* rawGetter = nullptr;
        const std::uintptr_t moduleBase =
            sprbedrock::memory::mappedModuleBase("libminecraftpe.so");
        const auto expectedGetter = moduleBase ? moduleBase + kBlockGetRva2662
                                               : std::uintptr_t{0};
        if (moduleBase && validObjectInstance(region, regionVtable) &&
            safeValue(regionVtable + 2u, rawGetter) &&
            spzr::mem::untagPointer(rawGetter) ==
                spzr::mem::untagAddress(expectedGetter) &&
            spzr::mem::plausibleCodePointer(rawGetter)) {
            g_blockGetterFn.store(reinterpret_cast<BlockGetterFn>(rawGetter),
                                  std::memory_order_release);
        } else {
            g_blockGetterFn.store(nullptr, std::memory_order_release);
        }
    } else {
        g_blockGetterFn.store(nullptr, std::memory_order_release);
    }
    return region;
}

std::size_t resolvePlayerStateVectorOffset2660(const void* player) noexcept {
    void** actorVtable = nullptr;
    if (!validObjectInstance(player, actorVtable)) {
        return g_resolvedActorStateVectorOffset;
    }
    if (actorVtable != g_checkedActorVtable) {
        g_checkedActorVtable = actorVtable;
        const auto probe = newer2660::decodeActorStateVectorOffset(
            96u,
            [&](std::size_t slot, std::uintptr_t& fnOut) noexcept {
                void* p = nullptr;
                if (!safeValue(actorVtable + slot, p)) return false;
                if (!spzr::mem::plausibleCodePointer(p)) return false;
                fnOut = spzr::mem::untagPointer(p);
                return true;
            },
            [](std::uintptr_t addr, std::uint32_t& wordOut) noexcept {
                return safeValue(reinterpret_cast<const void*>(addr), wordOut);
            });
#if defined(SPZR_TARGET_2670)
        // Never read an assumed 26.60/26.62 offset on 26.70. If the live
        // vtable cannot verify the position accessor, leave position unknown.
        g_resolvedActorStateVectorOffset = probe.autoDetected ? probe.offset : 0u;
#else
        g_resolvedActorStateVectorOffset = probe.offset;
#endif
        SPZR_LOGI("Newer Support Actor StateVectorComponent offset=0x{:x} "
                  "(autoDetected={}, crossConfirmed={}, getPosSlot={}, confirmSlot={})",
                  probe.offset, probe.autoDetected, probe.crossConfirmed,
                  probe.getPosSlot, probe.confirmSlot);
    }
    return g_resolvedActorStateVectorOffset;
}
#endif

void formatArm64Words(std::uintptr_t address, std::size_t count,
                      char* buf, std::size_t bufSize) noexcept {
    if (!buf || bufSize == 0) return;
    buf[0] = '\0';
    int used = 0;
    for (std::size_t i = 0; i < count && used + 10 < static_cast<int>(bufSize); ++i) {
        std::uint32_t word = 0;
        if (!safeValue(reinterpret_cast<const void*>(address + i * 4u), word)) break;
        used += std::snprintf(buf + used, bufSize - static_cast<std::size_t>(used),
                              "%s%08x", i == 0 ? "" : " ", word);
    }
}

void* waitOriginalPtr(void* const* slot) noexcept {
    void* fn = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (fn != nullptr) return fn;
    // pl::memory::HookData::rebuildChain() briefly links a newly chained detour
    // into the predecessor's originalFunc a few instructions before publishing
    // h->origin into *slot. Spin briefly so a concurrent frame is never dropped.
    for (int spin = 0; spin < 4096; ++spin) {
#if defined(__aarch64__)
        asm volatile("yield" ::: "memory");
#endif
        fn = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (fn != nullptr) return fn;
    }
    return nullptr;
}

#if defined(SPZR_NEWER_SUPPORT)
std::uint64_t clientUpdateDetour(void* self, std::uint64_t isInitFinished,
                                 std::uint64_t allowGameUpdate, std::uint64_t extra3,
                                 std::uint64_t extra4) noexcept {
    const auto original =
        reinterpret_cast<ClientUpdateFn>(waitOriginalPtr(&g_originalUpdateRaw));
    // Forward ALL argument registers and the untouched 64-bit result: mangling the
    // `bool` return or dropping `w2` would corrupt the client frame loop.
    std::uint64_t result = original
                               ? original(self, isInitFinished, allowGameUpdate, extra3, extra4)
                               : 0u;
    BedrockRuntime* runtime = g_runtime.load(std::memory_order_acquire);
    if (runtime != nullptr && runtime->isHookActive()) {
        runtime->onClientUpdate(self);
    }
    return result;
}
#else
void* clientUpdateDetour(void* self, bool value) noexcept {
    const auto original =
        reinterpret_cast<ClientUpdateFn>(waitOriginalPtr(&g_originalUpdateRaw));
    void* result = original ? original(self, value) : nullptr;
    BedrockRuntime* runtime = g_runtime.load(std::memory_order_acquire);
    if (runtime != nullptr && runtime->isHookActive()) {
        runtime->onClientUpdate(self);
    }
    return result;
}
#endif

} // namespace

BedrockRuntime& BedrockRuntime::instance() noexcept {
    static BedrockRuntime runtime;
    return runtime;
}

bool BedrockRuntime::load() noexcept {
    if (loaded_.exchange(true, std::memory_order_acq_rel)) return true;
    stopWatcher_.store(false, std::memory_order_release);
    g_runtime.store(this, std::memory_order_release);
    return true;
}

bool BedrockRuntime::enable() noexcept {
    if (!loaded_.load(std::memory_order_acquire)) return false;
    if (enabled_.exchange(true, std::memory_order_acq_rel)) return true;
    diagnosedHookRejected_ = false;
    stopWatcher_.store(false, std::memory_order_release);
    if (watcherThread_.joinable()) return true;
    try {
        watcherThread_ = std::thread(&BedrockRuntime::watcher, this);
    } catch (...) {
        enabled_.store(false, std::memory_order_release);
        SPZR_LOGE("could not start Bedrock attach worker");
        return false;
    }
    return true;
}

bool BedrockRuntime::disable() noexcept {
    enabled_.store(false, std::memory_order_release);
    diagnosedHookRejected_ = false;
    roomController_.withdraw();
    listenerVelocity_.reset();
    hadOcclusionModeSnapshot_ = false;
    wasAnyPerSourceActive_ = false;
    wasRtAudioActive_ = false;
    hadValidAcousticInputs_ = false;
    havePublishedRoom_ = false;
    lastPublishedWet_ = 0.0f;
    audio::FmodMasterEfxBridge::stop();
    audio::FmodSourceOcclusion::stop();
    audio::FmodChannelTap::stop();
    audio::FmodSourceTap::clearWorldActivity();
    audio::FmodSourceTap::uninstall();
    removeHook();
    world_.clear();
    region_.store(nullptr, std::memory_order_release);
    player_.store(nullptr, std::memory_order_release);
    haveListener_.store(false, std::memory_order_release);
    return true;
}

bool BedrockRuntime::unload() noexcept {
    disable();
    stopWatcher_.store(true, std::memory_order_release);
    if (watcherThread_.joinable() && watcherThread_.get_id() != std::this_thread::get_id()) {
        watcherThread_.join();
    }
    loaded_.store(false, std::memory_order_release);
    g_runtime.store(nullptr, std::memory_order_release);
    return true;
}

void BedrockRuntime::watcher() noexcept {
    while (!stopWatcher_.load(std::memory_order_acquire)) {
        if (enabled_.load(std::memory_order_acquire)) {
            if (!hookInstalled_.load(std::memory_order_acquire) &&
                !diagnosedHookRejected_) {
                // Do not gate the signature resolver on dlopen(RTLD_NOLOAD). Android's
                // linker can expose a loaded game library to dl_iterate_phdr while an
                // alias-based NOLOAD open still fails. That made the Bedrock driver
                // silently skip every scan, even though the FMOD side started normally.
                // The resolver itself checks whether libminecraftpe is mapped and emits
                // a rate-limited diagnostic when it is not, so it is safe to retry here.
                installHook();
            }
            // The preloader can become available after the mod has loaded, so the
            // menu registration is retried here rather than only at load time.
            pumpAudioWithoutHook();
            if (!menuRegistered_.load(std::memory_order_acquire) && !menuGaveUp_) {
                if (registerFeatureModules()) {
                    menuRegistered_.store(true, std::memory_order_release);
                    menuGaveUp_ = true; // success: never retry again
                    SPZR_LOGI("feature module cards registered on retry");
                } else if (++menuAttempts_ >= kMenuAttemptLimit) {
                    menuGaveUp_ = true;
                    SPZR_LOGW("feature module cards unavailable after {} attempts; "
                              "toggles stay at their defaults", menuAttempts_);
                }
            }
        }
        // The diagnostic file is flushed from this thread, so it keeps working even
        // when no game-thread tick exists (unresolved hook, menu only).
        spzr::diag::flushIfDue();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

void BedrockRuntime::dumpDiagnostics(const char* reason) noexcept {
    spzr::diag::dumpState(reason);
    spzr::diag::flushIfDue();
}

#if defined(SPZR_NEWER_SUPPORT)
namespace {

// True when the resolved entry sits at the RVA of `ClientInstance::update(bool,bool)`
// on a runtime build this edition was verified against. On 1.26.60 / 1.26.62 the
// function lives at 0x09b7b278 / 0x09b7b338; a *different* RVA is not proof of a bad
// build (every patch shifts everything), but the two dead-callback cases are.
constexpr std::uintptr_t kUpdateRva2660 = 0x09b7b278u;
constexpr std::uintptr_t kUpdateRva2662 = 0x09b7b338u;
// `0x09b6ed98` (1.26.60) / `0x09b6ee58` (1.26.62) is the dead non-virtual UI screen
// callback that SPZR Newer Support 0.1.9.6 hooked by mistake: the frame loop never
// ticked, so the FMOD tap attached but no acoustics ever ran.
constexpr std::uintptr_t kDeadUiCallbackRva2660 = 0x09b6ed98u;
constexpr std::uintptr_t kDeadUiCallbackRva2662 = 0x09b6ee58u;

} // namespace
#endif

void BedrockRuntime::pumpAudioWithoutHook() noexcept {
    if (!enabled_.load(std::memory_order_acquire)) return;
#if defined(SPZR_TARGET_2670)
    // The 26.70 build must not install FMOD hooks before the game-library
    // fingerprint gate succeeds. In particular, a wrong-edition load must not
    // keep an independently installed audio tap alive after hook refusal.
    if (!hookInstalled_.load(std::memory_order_acquire)) return;
#endif
    if (!audio::FmodSourceTap::installed()) {
        if (!audioSelfInitLogged_) {
            if (!spzr::audio::fmod_lookup::isModuleLoaded("libfmod.so")) {
                return; // FMOD not loaded yet; try again later
            }
            if (audio::FmodSourceTap::install()) {
                audioSelfInitLogged_ = true;
                SPZR_LOGI("FMOD source taps attached without the world hook "
                          "(playSound, source 3D, listener 3D)");
            } else {
                SPZR_LOGW("FMOD present but its wrappers could not be resolved");
            }
        }
        return;
    }
    // Once attached, the game-thread RoomAcousticController owns all wet parameters.
    if (hookInstalled_.load(std::memory_order_acquire)) return;
    // Engine attach only: keep EFX initialized and strictly silent (wet = 0.0) until
    // valid fresh world acoustics grant permission.
    audioPumpFrame_ += 30;
    audio::FmodMasterEfxBridge::tick(audio::FmodSourceTap::latestSystem(),
                                     FeatureState::instance().get().reverb,
                                     FeatureState::instance().get().echo, 0.0f);
}

bool BedrockRuntime::installHook() noexcept {
    if (hookInstalled_.load(std::memory_order_acquire)) return true;
#if defined(SPZR_NEWER_SUPPORT)
    g_blockIdentityEnabled.store(false, std::memory_order_release);
    g_blockGetterFn.store(nullptr, std::memory_order_release);
    g_blockIdentityFailureLogged.store(false, std::memory_order_release);
    g_blockShapeEnabled.store(false, std::memory_order_release);
    g_shapesBufferFreeFn.store(nullptr, std::memory_order_release);
#endif
    // 1) known prologue shapes (7 -> 6 -> 5 store pairs), 2) anchor fallback.
    auto updateMatch = sprbedrock::memory::resolveSignatureVariants(
        kClientUpdatePatterns, kClientUpdatePatternCount, "libminecraftpe.so");
    if (!updateMatch) {
        sprbedrock::memory::AnchorDiagnostic anchors[8]{};
        updateMatch = sprbedrock::memory::resolveByAnchor("libminecraftpe.so", anchors, 8);
        if (updateMatch) {
            SPZR_LOGI("ClientInstanceUpdate resolved by anchor fallback at 0x{:x}",
                      updateMatch.address);
        }
    }
#if defined(SPZR_NEWER_SUPPORT)
    const auto playerMatch = sprbedrock::memory::resolveSignatureVariants(
        newer2660::kGetLocalPlayerPatterns, newer2660::kGetLocalPlayerPatternCount,
        "libminecraftpe.so");
    const auto regionMatch = sprbedrock::memory::resolveSignatureVariants(
        newer2660::kGetRegionPatterns, newer2660::kGetRegionPatternCount,
        "libminecraftpe.so");
    const auto solidMatch = sprbedrock::memory::resolveSignatureVariants(
        newer2660::kBlockSolidPatterns, newer2660::kBlockSolidPatternCount,
        "libminecraftpe.so");
    const std::uintptr_t regionAddress = regionMatch.address;
    constexpr const char* kPrimaryDiagUpdatePat = newer2660::kClientUpdatePatterns[3];
    constexpr const char* kPrimaryDiagSolidPat = newer2660::kBlockSolidPatterns[0];
#else
    const auto playerMatch = sprbedrock::memory::resolveSignatureEx(
        kGetLocalPlayerPattern, "libminecraftpe.so");
    const auto solidMatch = sprbedrock::memory::resolveSignatureEx(
        kBlockSolidPattern, "libminecraftpe.so");
    constexpr const char* kPrimaryDiagUpdatePat = kClientUpdatePatterns[1];
    constexpr const char* kPrimaryDiagSolidPat = kBlockSolidPattern;
#endif
    std::uintptr_t updateAddress = updateMatch.address;
    const std::uintptr_t playerAddress = playerMatch.address;
    const std::uintptr_t solidAddress = solidMatch.address;

#if defined(SPZR_NEWER_SUPPORT)
    // Read-only cross-verification against the RTTI-anchored primary `ClientInstance`
    // vtable. On 1.26.60 / 1.26.62 slot 24 (+0xC0) is the real
    // `bool update(bool isInitFinished, bool allowGameUpdate)` @ 0x09b7b278 / 0x09b7b338,
    // while the byte pattern alone could in principle be spoofed by a lookalike in the
    // 342 MiB binary. Agreement is logged; a conflicting-but-verifying vtable slot wins
    // over the pattern so a future Clang reschedule cannot mis-target the frame hook.
    {
        const auto vtableMatch = sprbedrock::memory::resolveRttiPrimaryVtable(
            "libminecraftpe.so", "14ClientInstance");
        if (vtableMatch) {
            std::uintptr_t regionForAnchor = regionAddress;
            std::uintptr_t playerForAnchor = playerAddress;
            if (regionForAnchor == 0) {
                // Self-anchor through the same vtable so the slot arithmetic still works
                // when the `getRegion` signature could not be resolved.
                std::uintptr_t fn = 0;
                if (safeValue(reinterpret_cast<const void*>(
                                  vtableMatch.addressPoint +
                                  newer2660::kDefaultGetRegionSlot * sizeof(void*)),
                              fn)) {
                    regionForAnchor =
                        spzr::mem::untagPointer(reinterpret_cast<const void*>(fn));
                }
            }
            const auto resolved = newer2660::resolveClientUpdateFromVtable(
                regionForAnchor, playerForAnchor,
                [&](std::size_t slot, std::uintptr_t& out) noexcept {
                    void* raw = nullptr;
                    if (!safeValue(reinterpret_cast<const void*>(
                                       vtableMatch.addressPoint + slot * sizeof(void*)),
                                   raw)) {
                        return false;
                    }
                    out = spzr::mem::untagPointer(raw);
                    return true;
                },
                [](std::uintptr_t addr, std::uint32_t& word) noexcept {
                    return safeValue(reinterpret_cast<const void*>(addr), word);
                },
                [](std::uintptr_t addr) noexcept {
                    return spzr::mem::plausibleCodePointer(
                        reinterpret_cast<const void*>(addr));
                }, updateAddress);
            if (resolved.ok) {
                if (updateAddress == 0) {
                    SPZR_LOGI("ClientInstanceUpdate recovered from RTTI vtable slot {} "
                              "(+0x{:x}) at 0x{:x}, existingStub={}B",
                              resolved.slot, resolved.slot * 8, resolved.address,
                              resolved.existingStubBytes);
                    updateAddress = resolved.address;
                } else if (resolved.address != updateAddress) {
                    SPZR_LOGW("RTTI ClientInstance vtable slot {} ({}+0x{:x}) -> 0x{:x} "
                              "differs from pattern target 0x{:x}; preferring the verified "
                              "vtable entry",
                              resolved.slot, kRuntimeTargetLabel, resolved.slot * 8,
                              resolved.address, updateAddress);
                    updateAddress = resolved.address;
                } else {
                    SPZR_LOGI("ClientInstanceUpdate cross-verified: RTTI vtable slot {} "
                              "(+0x{:x}) == pattern target 0x{:x}, existingStub={}B",
                              resolved.slot, resolved.slot * 8, resolved.address,
                              resolved.existingStubBytes);
                }
            } else {
                SPZR_LOGI("RTTI ClientInstance vtable found at 0x{:x} but slot {} did not "
                          "verify (fieldsReady={}); keeping pattern target 0x{:x}",
                          vtableMatch.addressPoint,
                          newer2660::kDefaultClientUpdateSlot, resolved.address != 0,
                          updateAddress);
            }
        } else {
            SPZR_LOGW("RTTI ClientInstance primary vtable not uniquely resolvable; "
                      "falling back to signature/anchor target 0x{:x}", updateAddress);
        }
    }
#endif

    if (!updateAddress) {
        const auto report = sprbedrock::memory::scanDiagnostics(
            kPrimaryDiagUpdatePat, "libminecraftpe.so");
        if (!report.moduleFound) {
            if (!diagnosedMissingModule_) {
                diagnosedMissingModule_ = true;
                diagnosedMissingSignature_ = false;
                SPZR_LOGW("Bedrock library not mapped yet; hook scan deferred. "
                          "ClientInstanceUpdate=0x{:x} BlockSolid=0x{:x}",
                          updateAddress, solidAddress);
            }
        } else {
            diagnosedMissingModule_ = false;
            if (!diagnosedMissingSignature_) {
                diagnosedMissingSignature_ = true;
                SPZR_LOGW("Bedrock {} ClientInstanceUpdate unresolved; no game-thread "
                          "driver means no player position or acoustic updates "
                          "(PT_LOAD={}, readable={}, exec={}, scanned={} KiB, "
                          "execScanned={} KiB, partialExec={}, patternBytes={}, "
                          "ambiguity={}, BlockSolid=0x{:x})",
                          kRuntimeTargetLabel,
                          report.segments, report.readableSegments,
                          report.executableSegments, report.bytesScanned / 1024,
                          report.bytesExecutable / 1024,
                          report.partiallyMappedExecSegments, report.patternBytes,
                          updateMatch.hits, solidAddress);
                if (report.executableSegments > 0 && report.bytesExecutable < 64 * 1024)
                    SPZR_LOGW("hook scan reached only {} KiB of {} executable segment(s); "
                              "the signature scanner may not be covering the full game library",
                              report.bytesExecutable / 1024, report.executableSegments);
            }
        }
        return false;
    }
    diagnosedMissingModule_ = false;
    diagnosedMissingSignature_ = false;
    announcedScanPossible_ = true;

    std::size_t existingStubBytes = 0;
#if defined(__aarch64__)
    // Verify/rewind to the true AArch64 function entry so we never install a detour
    // after SP has already been decremented or LR signed by an earlier prologue word,
    // and cleanly recover the true entry when another mod/launcher hook already
    // occupies the head of ClientInstance::update.
    const auto entryCheck = arm64::normalizeFunctionEntry(
        updateAddress, [](std::uintptr_t addr, std::uint32_t& word) noexcept {
            return safeValue(reinterpret_cast<const void*>(addr), word);
        });
    if (!entryCheck.ok || entryCheck.entry == 0) {
        char prevWords[64]{};
        char words[64]{};
        if (updateAddress >= 16u) {
            formatArm64Words(updateAddress - 16u, 4, prevWords, sizeof(prevWords));
        }
        formatArm64Words(updateAddress, 4, words, sizeof(words));
        diagnosedHookRejected_ = true;
        SPZR_LOGE("ClientInstanceUpdate entry verification failed at 0x{:x} "
                  "({}, prev=[{}], words=[{}]); failing closed (no further retries)",
                  updateAddress, entryCheck.note, prevWords, words);
        return false;
    }
    existingStubBytes = entryCheck.existingStubBytes;
    char words[64]{};
    formatArm64Words(entryCheck.entry, 4, words, sizeof(words));
    SPZR_LOGI("ClientInstanceUpdate entry 0x{:x} (matched=0x{:x}, variant={}, rewound={}B, "
              "existingStub={}B, check={}, prologue=[{}])",
              entryCheck.entry, updateAddress, updateMatch.variant,
              entryCheck.rewoundBytes, existingStubBytes, entryCheck.note, words);
    updateAddress = entryCheck.entry;
#endif

#if defined(SPZR_TARGET_2670)
    // A distinct build fingerprint for the experimental 26.70 package. These
    // four exact RVAs must match the user-supplied audited binary; this is a
    // conservative guard, not a cryptographic game-build identification.
    const std::uintptr_t base2670 = sprbedrock::memory::mappedModuleBase("libminecraftpe.so");
    if (!newer2660::matches2670Fingerprint(base2670, updateAddress,
                                           regionAddress, playerAddress, solidAddress)) {
        SPZR_LOGE("26.70 experimental build fingerprint mismatch; game hook refused");
        diagnosedHookRejected_ = true;
        return false;
    }
#endif

    // Publish helper function pointers BEFORE live-patching ClientInstanceUpdate so
    // the first enabled frame sees the full resolved table without any race window.
    if (playerAddress != 0 &&
        spzr::mem::plausibleCodePointer(reinterpret_cast<const void*>(playerAddress))) {
        g_getLocalPlayerFn.store(reinterpret_cast<VtableGetterFn>(playerAddress),
                                 std::memory_order_release);
        SPZR_LOGI("ClientInstanceGetLocalPlayer resolved at 0x{:x} (slot {} fallback ready)",
                  playerAddress, kClientInstanceGetLocalPlayerSlot);
    } else {
        g_getLocalPlayerFn.store(nullptr, std::memory_order_release);
        SPZR_LOGI("ClientInstanceGetLocalPlayer signature unresolved (hits={}); using vtable slot {}",
                  playerMatch.hits, kClientInstanceGetLocalPlayerSlot);
    }

#if defined(SPZR_NEWER_SUPPORT)
    g_checkedClientVtable = nullptr;
    g_checkedActorVtable = nullptr;
    g_resolvedActorStateVectorOffset = kActorStateVectorComponentOffset;
    if (regionAddress != 0 &&
        spzr::mem::plausibleCodePointer(reinterpret_cast<const void*>(regionAddress))) {
        g_getRegionFn.store(reinterpret_cast<VtableGetterFn>(regionAddress),
                            std::memory_order_release);
        SPZR_LOGI("ClientInstanceGetRegion resolved at 0x{:x} (slot {} fallback ready)",
                  regionAddress, kClientInstanceGetRegionSlot);
    } else {
        g_getRegionFn.store(nullptr, std::memory_order_release);
        SPZR_LOGI("ClientInstanceGetRegion signature unresolved (hits={}); using verified vtable slot {}",
                  regionMatch.hits, kClientInstanceGetRegionSlot);
    }
#endif

    if (solidAddress != 0 &&
        spzr::mem::plausibleCodePointer(reinterpret_cast<const void*>(solidAddress))) {
#if defined(SPZR_NEWER_SUPPORT)
        bool slotDecoded = false;
        const std::size_t decodedSlot = newer2660::decodeBlockSolidThunkSlot(
            solidAddress,
            [](std::uintptr_t addr, std::uint32_t& wordOut) noexcept {
                return safeValue(reinterpret_cast<const void*>(addr), wordOut);
            },
            &slotDecoded);
        g_blockSolidVtableSlot.store(decodedSlot, std::memory_order_release);
        SPZR_LOGI("BlockSolid thunk vtable slot={} (0x{:x}, decoded={})",
                  decodedSlot, decodedSlot * sizeof(void*), slotDecoded);
#endif
        g_solidFunction.store(reinterpret_cast<SolidFn>(solidAddress),
                              std::memory_order_release);
        SPZR_LOGI("world block query attached at 0x{:x} (ambiguity={}, updateAmbiguity={})",
                  solidAddress, solidMatch.hits, updateMatch.hits);
    } else {
        g_solidFunction.store(nullptr, std::memory_order_release);
        static bool warnedNoWorldQuery = false;
        if (!warnedNoWorldQuery) {
            warnedNoWorldQuery = true;
            const auto report = sprbedrock::memory::scanDiagnostics(
                kPrimaryDiagSolidPat, "libminecraftpe.so");
            SPZR_LOGW("world block query unresolved (BlockSolid=0x0, ambiguity={}, "
                      "patternBytes={}, execScanned={} KiB). Consequence: occlusion and "
                      "room acoustics stay fail-closed (silent wet return, untouched dry "
                      "audio) while the frame hook remains attached.",
                      solidMatch.hits, report.patternBytes, report.bytesExecutable / 1024);
        }
    }

    // Pass static g_originalUpdateRaw directly: hookWithExistingStub() publishes the
    // trampoline into it before patching instructions, and preloader hook chains
    // seamlessly link onto any pre-existing mod/launcher hook at updateAddress.
    __atomic_store_n(&g_originalUpdateRaw, nullptr, __ATOMIC_RELEASE);
    const int rc = sprbedrock::memory::hookWithExistingStub(
        reinterpret_cast<void*>(updateAddress),
        reinterpret_cast<void*>(&clientUpdateDetour),
        &g_originalUpdateRaw,
        existingStubBytes);
    if (rc != 0 || __atomic_load_n(&g_originalUpdateRaw, __ATOMIC_ACQUIRE) == nullptr) {
        __atomic_store_n(&g_originalUpdateRaw, nullptr, __ATOMIC_RELEASE);
        diagnosedHookRejected_ = true;
        SPZR_LOGE("ClientInstanceUpdate hook refused at 0x{:x} (rc={}, existingStub={}B; "
                  "no further retries)",
                  updateAddress, rc, existingStubBytes);
        return false;
    }

#if defined(SPZR_NEWER_SUPPORT)
    // ---------------------------------------------------------------------
    // Runtime build fingerprint + wrong-edition guard.
    // ---------------------------------------------------------------------
    // A user report on 1.26.62 showed every helper resolving correctly while the
    // *hooked* address was 0x09b6ee58 - the dead UI callback the shipped 0.1.9.6
    // package picked. Reproducing that here costs one log line and turns a silent
    // "audio does nothing" into a named cause.
    {
        const std::string modulePath =
            sprbedrock::memory::mappedModulePath("libminecraftpe.so");
        const std::string buildVersion =
            sprbedrock::memory::parseBedrockVersionFromPath(modulePath);
        SPZR_LOGI("runtime library: path={} version={}", modulePath.empty() ? "(unmapped)" : modulePath,
                  buildVersion.empty() ? "(unparsed)" : buildVersion);

        const std::uintptr_t rva = updateAddress -
                                   (reinterpret_cast<std::uintptr_t>(
                                        sprbedrock::memory::mappedModuleBase("libminecraftpe.so")));
        const bool blockIdentityBuild = (rva == kUpdateRva2662);
        g_blockIdentityEnabled.store(blockIdentityBuild, std::memory_order_release);
        SPZR_LOGW("BAR identity reader: experimental 1.26.62 path {} (BlockType name layout not binary-verified)",
                  blockIdentityBuild ? "enabled" : "disabled; using unknown/fallback");
        // Collision-shape provider: same exact-build gate plus the audited
        // game buffer-release stub (operator-delete GOT entry). Without both,
        // raycasts keep the solid-cube fallback.
        const auto shapeModuleBase = reinterpret_cast<std::uintptr_t>(
            sprbedrock::memory::mappedModuleBase("libminecraftpe.so"));
        void* shapesFreeRaw = shapeModuleBase
            ? reinterpret_cast<void*>(shapeModuleBase + kShapesBufferFreeRva2662)
            : nullptr;
        const bool shapeBuild = blockIdentityBuild && shapesFreeRaw &&
                                spzr::mem::plausibleCodePointer(shapesFreeRaw);
        g_shapesBufferFreeFn.store(
            shapeBuild ? reinterpret_cast<ShapesBufferFreeFn>(shapesFreeRaw) : nullptr,
            std::memory_order_release);
        g_blockShapeEnabled.store(shapeBuild, std::memory_order_release);
        SPZR_LOGW("collision-shape provider: experimental 1.26.62 path {} "
                  "(door/partial-block shapes; fail-closed to solid-cube fallback)",
                  shapeBuild ? "enabled" : "disabled");
        const bool deadUiCallback =
            (rva == kDeadUiCallbackRva2660 || rva == kDeadUiCallbackRva2662);
        if (deadUiCallback) {
            SPZR_LOGE("REFUSING to keep the hook: 0x{:x} is RVA 0x{:x}, the dead non-virtual "
                      "UI screen callback that SPZR Newer Support 0.1.9.6 hooked by mistake. "
                      "No frame would ever tick, so no acoustics would ever run. This build of "
                      "the mod is stale: install SPZR Newer Support {} "
                      "(slot 24 of the RTTI ClientInstance vtable).",
                      updateAddress, rva, spzr::version::Version);
            return false;
        }
        const bool knownVerifiedRva = (rva == kUpdateRva2660 || rva == kUpdateRva2662);
        if (knownVerifiedRva) {
            SPZR_LOGI("ClientInstanceUpdate verified at RVA 0x{:x} ({} build, slot {})", rva,
                      rva == kUpdateRva2660 ? "1.26.60" : "1.26.62",
                      newer2660::kDefaultClientUpdateSlot);
        } else if (!buildVersion.empty()) {
            SPZR_LOGW("ClientInstanceUpdate at RVA 0x{:x}, which is neither the verified "
                      "1.26.60 (0x{:x}) nor 1.26.62 (0x{:x}) entry; the runtime build appears "
                      "to be {} and the signature/anchor+vtable path accepted it. If audio "
                      "stays silent, send this log: the RVA is the retarget value.",
                      rva, kUpdateRva2660, kUpdateRva2662, buildVersion);
        } else {
            SPZR_LOGW("ClientInstanceUpdate at unverified RVA 0x{:x} (runtime version could "
                      "not be parsed); proceeding on the signature+anchor+vtable verdict.",
                      rva);
        }
    }
#endif

    g_updateTarget.store(reinterpret_cast<void*>(updateAddress), std::memory_order_release);
    hookInstalled_.store(true, std::memory_order_release);
    SPZR_LOGI("Bedrock {} frame/world hooks attached (safeRead=pipe, sigsysFree=true)",
              kRuntimeTargetLabel);
    if (audio::FmodSourceTap::install()) {
        SPZR_LOGI("FMOD source taps attached; OpenAL Soft EFX master bridge will start after FMOD system initialization");
    } else {
        g_fmodTapFailureLogged.store(true, std::memory_order_release);
        SPZR_LOGW("FMOD source tap not attached yet; original game audio is untouched");
    }
    return true;
}

void BedrockRuntime::removeHook() noexcept {
    // Flip hookInstalled_ false FIRST so any concurrent frame takes the pass-through
    // branch, wait briefly for an in-flight onClientUpdate() to finish, then unhook.
    if (!hookInstalled_.exchange(false, std::memory_order_acq_rel)) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const void* target = g_updateTarget.exchange(nullptr, std::memory_order_acq_rel);
    if (target) {
        sprbedrock::memory::unhook(const_cast<void*>(target),
                                   reinterpret_cast<void*>(&clientUpdateDetour));
    }
    __atomic_store_n(&g_originalUpdateRaw, nullptr, __ATOMIC_RELEASE);
    g_getLocalPlayerFn.store(nullptr, std::memory_order_release);
#if defined(SPZR_NEWER_SUPPORT)
    g_getRegionFn.store(nullptr, std::memory_order_release);
    g_blockGetterFn.store(nullptr, std::memory_order_release);
    g_blockIdentityEnabled.store(false, std::memory_order_release);
    g_blockShapeEnabled.store(false, std::memory_order_release);
    g_shapesBufferFreeFn.store(nullptr, std::memory_order_release);
    g_blockSolidVtableSlot.store(newer2660::kDefaultBlockSolidVtableSlot,
                                 std::memory_order_release);
    g_checkedClientVtable = nullptr;
    g_clientSlots = {};
    g_checkedActorVtable = nullptr;
    g_resolvedActorStateVectorOffset = kActorStateVectorComponentOffset;
#endif
    g_solidFunction.store(nullptr, std::memory_order_release);
    SPZR_LOGI("Bedrock update hook detached");
}

void BedrockRuntime::onClientUpdate(void* client) noexcept {
    if (!enabled_.load(std::memory_order_acquire) || !client) return;
    void** clientVtable = nullptr;
    if (!validObjectInstance(client, clientVtable)) return;

    clientInstance_.store(client, std::memory_order_release);
    const std::uint64_t frame = frames_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (frame == 1U) {
        SPZR_LOGI("first game frame active: client={} vtable={}",
                  client, static_cast<const void*>(clientVtable));
        spzr::diag::flushIfDue();
    }

    // FMOD may be loaded a little after the game library; retry on the game
    // thread until its exported wrappers are available.
    if (!audio::FmodSourceTap::installed() && (frame % 60U) == 0U) {
        if (audio::FmodSourceTap::install()) {
            SPZR_LOGI("FMOD source taps attached (playSound, source 3D, listener 3D); effects route pending");
        }
    }
    if (audio::FmodSourceTap::installed() && (frame % 300U) == 0U) {
        const auto counts = audio::FmodSourceTap::snapshot();
        static std::uint64_t shownPlay = 0, shownSources = 0, shownListeners = 0;
        if (counts.playSoundCalls != shownPlay || counts.positionedSources != shownSources ||
            counts.listenerUpdates != shownListeners) {
            SPZR_LOGI("FMOD tap observed: playSound={}, source3D={}, listener3D={}, last=({:.2f},{:.2f},{:.2f})",
                      counts.playSoundCalls, counts.positionedSources,
                      counts.listenerUpdates, counts.sourceX, counts.sourceY,
                      counts.sourceZ);
            shownPlay = counts.playSoundCalls;
            shownSources = counts.positionedSources;
            shownListeners = counts.listenerUpdates;
        }
        static std::uint64_t shownUi = 0, shownWorld3D = 0, shownUnknownMode = 0;
        if (counts.uiSoundCalls != shownUi ||
            counts.explicit3DWorldCandidates != shownWorld3D ||
            counts.unknownModeCalls != shownUnknownMode) {
            SPZR_LOGI("FMOD EFX source census: explicit3D={}, UI-excluded={}, unknownMode={}, lastMode=0x{:x}, getMode={}, getName={}",
                      counts.explicit3DWorldCandidates, counts.uiSoundCalls,
                      counts.unknownModeCalls, counts.lastChannelMode,
                      counts.modeQueryAvailable, counts.soundNameQueryAvailable);
            shownUi = counts.uiSoundCalls;
            shownWorld3D = counts.explicit3DWorldCandidates;
            shownUnknownMode = counts.unknownModeCalls;
        }
        const auto occlusion = audio::FmodSourceOcclusion::status();
        static std::uint32_t shownOcclusionSources = 0;
        static std::uint64_t shownDopplerUpdates = 0;
        static bool showedOcclusionProcessing = false;
        if (occlusion.attachedSources != shownOcclusionSources ||
            occlusion.dopplerUpdates != shownDopplerUpdates ||
            (!showedOcclusionProcessing && occlusion.processedBlocks > 0)) {
            SPZR_LOGI("FMOD source occlusion/doppler: sources={}, processed={}, "
                      "evals={}, gain={:.2f}, cutoff={:.2f}, doppler={:.3f} (updates={}, pitchCtrl={})",
                      occlusion.attachedSources, occlusion.processedBlocks,
                      occlusion.evaluatedSources, occlusion.lastGain,
                      occlusion.lastCutoff, occlusion.lastDopplerPitch,
                      occlusion.dopplerUpdates, occlusion.pitchControlAvailable);
            shownOcclusionSources = occlusion.attachedSources;
            shownDopplerUpdates = occlusion.dopplerUpdates;
            showedOcclusionProcessing = occlusion.processedBlocks > 0;
        }
    }

    // Never query BlockSource on the main menu or while loading when no local player
    // exists: only an active local player owns a live region.
    void* player = queryLocalPlayer(client);
    player_.store(player, std::memory_order_release);

    spr::Vec3 position{};
    spr::Vec3 velocityAnchor{};
    bool havePosition = false;
    void* component = nullptr;
    GamePosition raw{};
#if defined(SPZR_NEWER_SUPPORT)
    const std::size_t stateVecOffset =
        (player != nullptr) ? resolvePlayerStateVectorOffset2660(player)
                            : kActorStateVectorComponentOffset;
#else
    constexpr std::size_t stateVecOffset = kActorStateVectorComponentOffset;
#endif
    const bool readOk = player != nullptr && stateVecOffset != 0 &&
                        safeField(player, stateVecOffset, component) &&
                        component != nullptr &&
                        safeValue(component, raw);
    const bool valuesOk = readOk && std::isfinite(raw.x) && std::isfinite(raw.y) &&
                          std::isfinite(raw.z) && std::abs(raw.x) < kWorldLimit &&
                          std::abs(raw.y) < kWorldLimit && std::abs(raw.z) < kWorldLimit;
    if (valuesOk) {
        // Bedrock LocalPlayer StateVectorComponent::mPos already includes the 1.62 m
        // standing height offset (verified against FMOD listener coordinates in live
        // 1.26.52 telemetry). Do not add a second +1.62 m offset or the listener ends
        // up inside the ceiling of 2-3 block rooms and misses ceiling/wall occlusion.
        position = {raw.x, raw.y, raw.z};
        velocityAnchor = position;
        havePosition = true;
        // In first-person sneaking/swimming/crawling, FMOD's listener tracks the true
        // lowered camera ear height while remaining horizontally co-located with the
        // player; ignore third-person cameras displaced > 1.2 m from the player body.
        if (audio::FmodSourceTap::installed()) {
            const auto tap = audio::FmodSourceTap::snapshot();
            if (tap.listenerUpdates > 0 && std::isfinite(tap.listenerX) &&
                std::isfinite(tap.listenerY) && std::isfinite(tap.listenerZ) &&
                (tap.listenerX != 0.0f || tap.listenerY != 0.0f || tap.listenerZ != 0.0f)) {
                const double dx = static_cast<double>(tap.listenerX) - position.x;
                const double dy = static_cast<double>(tap.listenerY) - position.y;
                const double dz = static_cast<double>(tap.listenerZ) - position.z;
                if ((dx * dx + dz * dz) <= (1.2 * 1.2) && std::abs(dy) <= 1.5) {
                    position = {tap.listenerX, tap.listenerY, tap.listenerZ};
                }
            }
        }
    }

#if defined(SPZR_NEWER_SUPPORT)
    void* region = queryRegion2660(client, player);
#else
    void* region = (player != nullptr)
        ? virtualCall0(client, kClientInstanceGetRegionSlot)
        : nullptr;
    if (region != nullptr) {
        void** regionVtable = nullptr;
        if (!validObjectInstance(region, regionVtable)) {
            region = nullptr;
        }
    }
#endif

    if (!havePosition) {
        static int reportedPositionFailure = -1;
        const int reason = !player ? 0 : (!component ? 1 : (!readOk ? 2 : (!valuesOk ? 3 : -1)));
        if (reason >= 0 && reason != reportedPositionFailure) {
            reportedPositionFailure = reason;
            const char* what = reason == 0   ? "no local player (main menu or loading screen)"
                               : reason == 1 ? "state vector component is null"
                               : reason == 2 ? "state vector component is not readable"
                                             : "state vector held non-finite or out-of-range values";
            SPZR_LOGI("listener inactive: {}; acoustics stay silent and dry audio passes through "
                      "(client={}, player={}, stateVecOff=0x{:x})",
                      what, client != nullptr, player != nullptr, stateVecOffset);
        }
    }

    const void* priorRegion = region_.exchange(region, std::memory_order_acq_rel);
    if (region && region != priorRegion && priorRegion != nullptr) {
        // Dimension transition (Overworld <-> Nether <-> End): release channels
        // tracked at the old dimension's coordinates before binding the new region.
        audio::FmodSourceOcclusion::stop();
        audio::FmodChannelTap::stop();
        hadOcclusionModeSnapshot_ = false;
        wasAnyPerSourceActive_ = false;
        haveLastMeasuredPos_ = false;
    }
    if (region) {
        // Refresh the optional callback every frame: the exact-build gate is finalized
        // just after the hook is installed, and may become available after first bind.
        BedrockBlockWorld::BlockIdentityFn identityFn = nullptr;
#if defined(SPZR_NEWER_SUPPORT)
        if (g_blockIdentityEnabled.load(std::memory_order_acquire) &&
            g_blockGetterFn.load(std::memory_order_acquire) != nullptr) {
            identityFn = &copyBlockIdentity2662;
        }
#endif
        world_.bind(region, g_solidFunction.load(std::memory_order_acquire),
                    std::this_thread::get_id(), 0.75f, identityFn);
#if defined(SPZR_NEWER_SUPPORT)
        // bind() drops the shape provider when the region/solid/thread identity
        // changes; re-arm it immediately after, on the game thread, so doors and
        // other partial blocks report their audited collector boxes.
        world_.setVerifiedShapeProvider(
            g_blockShapeEnabled.load(std::memory_order_acquire) &&
                    g_blockGetterFn.load(std::memory_order_acquire) != nullptr &&
                    g_shapesBufferFreeFn.load(std::memory_order_acquire) != nullptr
                ? &copyBlockShape2662
                : nullptr);
        // Air short-circuit: same identity gate as the BAR reader; without it
        // the collector keeps answering air (slower, identical verdicts).
        world_.setVerifiedTypePtrProvider(
            g_blockIdentityEnabled.load(std::memory_order_acquire) &&
                    g_blockGetterFn.load(std::memory_order_acquire) != nullptr
                ? &copyBlockTypePtr2662
                : nullptr);
#endif
        world_.beginQueryFrame();
        if (region != priorRegion) {
            // Region A -> B keeps channels attached: invalidate cached
            // per-source reflection measurements from the previous world.
            audio::FmodSourceOcclusion::notifyWorldChanged();
            if (identityFn) {
                SPZR_LOGW("experimental BAR block-ID reader enabled for verified 1.26.62 getBlock path; "
                          "BlockType name layout remains unverified and may fail closed to fallback");
            } else {
                SPZR_LOGW("BAR block identity accessor unavailable; raycast hits remain unknown and use fallback");
            }
        }
    } else if (priorRegion) {
        world_.clear();
        audio::FmodSourceOcclusion::stop();
        audio::FmodChannelTap::stop();
        audio::FmodSourceTap::clearWorldActivity();
        haveLastMeasuredPos_ = false;
    }

    bool listenerFromFmod = false;
    if (!havePosition && player != nullptr && region != nullptr &&
        audio::FmodSourceTap::installed()) {
        const auto tap = audio::FmodSourceTap::snapshot();
        if (tap.listenerUpdates > 0) {
            const spr::Vec3 candidate{tap.listenerX, tap.listenerY, tap.listenerZ};
            const bool plausible =
                std::isfinite(candidate.x) && std::isfinite(candidate.y) &&
                std::isfinite(candidate.z) &&
                std::abs(candidate.x) < kWorldLimit && std::abs(candidate.y) < kWorldLimit &&
                std::abs(candidate.z) < kWorldLimit &&
                (candidate.x != 0.0 || candidate.y != 0.0 || candidate.z != 0.0);
            if (plausible) {
                position = candidate;
                velocityAnchor = candidate;
                havePosition = true;
                listenerFromFmod = true;
                static bool announcedFmodListener = false;
                if (!announcedFmodListener) {
                    announcedFmodListener = true;
                    SPZR_LOGI("listener position from FMOD ({:.2f}, {:.2f}, {:.2f}) after "
                              "{} update(s)",
                              position.x, position.y, position.z,
                              static_cast<unsigned long long>(tap.listenerUpdates));
                }
            }
        }
    }

    if (havePosition) {
        listenerX_.store(position.x, std::memory_order_relaxed);
        listenerY_.store(position.y, std::memory_order_relaxed);
        listenerZ_.store(position.z, std::memory_order_relaxed);
    }

    const bool haveRegion = (region != nullptr) && world_.available();
    const bool worldAvailable = world_.available();
    const bool solidQueryAvailable =
        g_solidFunction.load(std::memory_order_acquire) != nullptr;
    haveListener_.store(havePosition && haveRegion, std::memory_order_release);

    const int positionSource = !havePosition ? 0 : (listenerFromFmod ? 2 : 1);
    static int lastPositionSource = -1;
    static bool lastWorldAvailable = false;
    static bool lastRegionPresent = false;
    static bool lastSolidQueryAvailable = false;
    static bool inputStateLogged = false;
    const bool inputStateChanged = !inputStateLogged ||
        positionSource != lastPositionSource || worldAvailable != lastWorldAvailable ||
        (region != nullptr) != lastRegionPresent ||
        solidQueryAvailable != lastSolidQueryAvailable;
    if (inputStateChanged || (frame % 600U) == 0U) {
        const auto tap = audio::FmodSourceTap::snapshot();
        const char* sourceName = positionSource == 2 ? "FMOD listener fallback" :
                                 positionSource == 1 ? "game player component" : "none";
        SPZR_LOGI("SPZR acoustic inputs: frame={}, client={}, player={}, component={}, "
                  "regionPresent={}, solidQuery={}, worldAvailable={}, "
                  "positionSource='{}', gameReadOk={}, gameValuesOk={}, "
                  "usedPos=({:.2f},{:.2f},{:.2f}), haveListener={}, "
                  "FMOD listener=({:.2f},{:.2f},{:.2f}), listenerUpdates={}",
                  static_cast<unsigned long long>(frame), client != nullptr,
                  player != nullptr, component != nullptr, region != nullptr,
                  solidQueryAvailable, worldAvailable, sourceName, readOk, valuesOk,
                  position.x, position.y, position.z, havePosition && haveRegion,
                  tap.listenerX, tap.listenerY, tap.listenerZ,
                  static_cast<unsigned long long>(tap.listenerUpdates));
        lastPositionSource = positionSource;
        lastWorldAvailable = worldAvailable;
        lastRegionPresent = region != nullptr;
        lastSolidQueryAvailable = solidQueryAvailable;
        inputStateLogged = true;
    }
    if (!havePosition || !worldAvailable) {
        const int reason = !havePosition ? 1 : (!region ? 2 : (!solidQueryAvailable ? 3 : 4));
        static int lastSkipReason = -1;
        if (reason != lastSkipReason) {
            const char* what = reason == 1 ? "no valid listener position" :
                               reason == 2 ? "no world region" :
                               reason == 3 ? "world solid-query unresolved" :
                                             "world adapter unavailable";
            SPZR_LOGI("SPZR acoustics standby: {}; havePosition={}, regionPresent={}, "
                      "solidQuery={}, worldAvailable={}",
                      what, havePosition, region != nullptr, solidQueryAvailable,
                      worldAvailable);
            lastSkipReason = reason;
        }
    }

    const auto measurementNow = std::chrono::steady_clock::now();
    const double nowSeconds =
        std::chrono::duration<double>(measurementNow.time_since_epoch()).count();
    // Use the exact same CLOCK_MONOTONIC timebase as FmodSourceTap so per-source
    // idle decay and finite-difference velocities share one clock authority.
    const std::uint64_t monoNs = audio::FmodSourceTap::nowMonotonicNs();
    const double kinNowSec =
        (monoNs > 0) ? (static_cast<double>(monoNs) * 1.0e-9) : nowSeconds;
    const auto features = FeatureState::instance().get();
    // HRTF is an independent direct-audio route, not an EFX send: keep its toggle
    // synchronized even while the room permission gate is closed or the player is in UI.
    const bool hrtfAccepted = audio::PushSourceRenderer::setHrtfEnabled(features.hrtf);
    if (features.hrtf && audio::PushSourceRenderer::running() && !hrtfAccepted) {
        // Do not leave a menu card claiming an active effect when this OpenAL device
        // cannot provide HRTF. A later user toggle can retry after audio is initialized.
        FeatureState::instance().setHrtf(false);
    }
    if (features.hrtf && hrtfAccepted && audio::FmodSourceTap::installed()) {
        audio::FmodChannelTap::forEachActiveChannel(&publishHrtfPoseToChannel);
    }
    void* fmodSystem = audio::FmodSourceTap::latestSystem();
    const bool inLoadedWorld = havePosition && player != nullptr && region != nullptr;
    const bool inputsValid = havePosition && region != nullptr && world_.available();
    const bool regionChanged = (region != priorRegion);

    // FPS requirement guard: the audio path must leave the device at
    // 100-120 fps. When the smoothed rate sits below 100 for a sustained
    // window, name the dominant suspect from counters we already keep, so a
    // shortfall always ships with a cause instead of a shrug. Transient
    // hitches do not arm it (2 s), and reports are rate-limited to one per
    // 10 s. Host tests cannot measure device fps (no renderer); this guard
    // is the requirement check and its verdict is the device-side evidence.
    static double s_fpsPrevSec = 0.0;
    static double s_fpsEma = 0.0;
    static double s_fpsBelowSince = -1.0;
    static double s_fpsLastReport = -1.0;
    static std::uint64_t s_fpsRepCalls = 0;
    static std::uint64_t s_fpsRepAir = 0;
    static std::uint64_t s_fpsRepCache = 0;
    static std::uint64_t s_fpsRepNoProv = 0;
    static std::uint64_t s_fpsRepTypeShape = 0;
    if (inLoadedWorld) {
        double frameDt = 0.0;
        if (s_fpsPrevSec > 0.0) {
            frameDt = nowSeconds - s_fpsPrevSec;
            // Skip loading-scale gaps; they are not frame times.
            if (frameDt > 0.0 && frameDt < 1.0) {
                const double fps = 1.0 / frameDt;
                s_fpsEma = s_fpsEma <= 0.0 ? fps : s_fpsEma * 0.92 + fps * 0.08;
            }
        }
        s_fpsPrevSec = nowSeconds;

        // Freeze detector: a single frame over 250 ms is the "shutter
        // freeze" players feel even when the EMA stays high. Name what moved
        // during the freeze frame - collector counters jumping means our
        // burst work caused it; flat counters clear the audio path and point
        // at chunk generation / base game load instead. Rate-limited.
        static double s_lastFreezeLog = -1.0;
        static std::uint64_t s_frzCalls = 0;
        static std::uint64_t s_frzAir = 0;
        static std::uint64_t s_frzCache = 0;
        static std::uint64_t s_frzTypeShape = 0;
        // Baselines advance EVERY frame so the deltas describe the freeze
        // frame itself. When they only advanced on an actual freeze log the
        // deltas spanned seconds of normal work and blamed our path for
        // vanilla hiccups (spzr-log-2: d=911 accumulated over 34 s was
        // attributed to one 894 ms rain/entity frame).
        const auto frzCalls = shapestats::calls.load(std::memory_order_relaxed);
        const auto frzAir =
            shapestats::airShortCircuits.load(std::memory_order_relaxed);
        const auto frzCache = shapestats::cacheHits.load(std::memory_order_relaxed);
        const auto frzTypeShape =
            shapestats::typeShapeShortCircuits.load(std::memory_order_relaxed);
        const auto dCalls = frzCalls - s_frzCalls;
        const auto dAir = frzAir - s_frzAir;
        const auto dCache = frzCache - s_frzCache;
        const auto dTypeShape = frzTypeShape - s_frzTypeShape;
        s_frzCalls = frzCalls;
        s_frzAir = frzAir;
        s_frzCache = frzCache;
        s_frzTypeShape = frzTypeShape;
        if (frameDt > 0.25 && (nowSeconds - s_lastFreezeLog) >= 5.0) {
            const char* cause =
                (dCalls >= 50)
                    ? "voxel-shape collector burst during the freeze frame (our path)"
                    : "counters flat - freeze outside the audio path (chunk gen/game load)";
            SPZR_LOGW(
                "frame freeze: {:.0f} ms frame (ema {:.0} fps, voxelShapes={}): "
                "shapeCalls+d={} air+d={} typeShape+d={} cache+d={} -> {}",
                frameDt * 1000.0, s_fpsEma,
                features.voxelShapes ? "On" : "Off",
                dCalls, dAir, dTypeShape, dCache, cause);
            s_lastFreezeLog = nowSeconds;
        }
        if (s_fpsEma > 0.0 && s_fpsEma < 100.0) {
            if (s_fpsBelowSince < 0.0) {
                s_fpsBelowSince = nowSeconds;
                // The report window starts when the shortfall arms.
                s_fpsRepCalls = shapestats::calls.load(std::memory_order_relaxed);
                s_fpsRepAir = shapestats::airShortCircuits.load(std::memory_order_relaxed);
                s_fpsRepCache = shapestats::cacheHits.load(std::memory_order_relaxed);
                s_fpsRepNoProv = shapestats::noProvider.load(std::memory_order_relaxed);
                s_fpsRepTypeShape =
                    shapestats::typeShapeShortCircuits.load(std::memory_order_relaxed);
            }
            if ((nowSeconds - s_fpsBelowSince) >= 2.0 &&
                (nowSeconds - s_fpsLastReport) >= 10.0) {
                const auto calls = shapestats::calls.load(std::memory_order_relaxed);
                const auto air = shapestats::airShortCircuits.load(std::memory_order_relaxed);
                const auto cache = shapestats::cacheHits.load(std::memory_order_relaxed);
                const auto noProv = shapestats::noProvider.load(std::memory_order_relaxed);
                const auto typeShape =
                    shapestats::typeShapeShortCircuits.load(std::memory_order_relaxed);
                const auto dCalls = calls - s_fpsRepCalls;
                const auto dAir = air - s_fpsRepAir;
                const auto dCache = cache - s_fpsRepCache;
                const auto dNoProv = noProv - s_fpsRepNoProv;
                const auto dTypeShape = typeShape - s_fpsRepTypeShape;
                const char* cause = nullptr;
                if (!features.voxelShapes) {
                    cause = "voxel shapes are OFF - not the shape path; suspect "
                            "room/source pass bursts or base game load";
                } else if (dCalls >= 500) {
                    cause = "voxel-shape collector is the primary suspect "
                            "(per-cell game queries on this window)";
                } else if (dNoProv >= 500) {
                    cause = "shape provider unbound (noProvider climbing)";
                } else {
                    cause = "no audio-shape suspect dominant - base game/renderer "
                            "load or room/source pass bursts";
                }
                SPZR_LOGW(
                    "fps guard: {:.0} fps below the100-120 requirement for {:.1}s "
                    "(voxelShapes={} sourceLimit={}): window shapeCalls={} air={} "
                    "typeShape={} cache={} noProvider={} -> {}",
                    s_fpsEma, nowSeconds - s_fpsBelowSince,
                    features.voxelShapes ? "On" : "Off",
                    features.voxelShapes ? 192u : 448u,
                    dCalls, dAir, dTypeShape, dCache, dNoProv, cause);
                s_fpsLastReport = nowSeconds;
                s_fpsRepCalls = calls;
                s_fpsRepAir = air;
                s_fpsRepCache = cache;
                s_fpsRepTypeShape = typeShape;
                s_fpsRepNoProv = noProv;
            }
        } else {
            s_fpsBelowSince = -1.0;
        }
    } else {
        // Menus/loading: re-arm cleanly so resume does not inherit stale times.
        s_fpsPrevSec = 0.0;
        s_fpsEma = 0.0;
        s_fpsBelowSince = -1.0;
    }

    // Compute smooth, teleport-safe listener velocity for 3D Doppler. Reset on world
    // exit or dimension/region transitions so teleports never produce pitch spikes.
    spr::Vec3 listenerVel{};
    if (!inLoadedWorld) {
        listenerVelocity_.reset();
    } else if (regionChanged || !listenerVelocity_.initialized()) {
        listenerVelocity_.resetTo(velocityAnchor, kinNowSec);
    } else {
        listenerVel = listenerVelocity_.observe(
            velocityAnchor, kinNowSec, audio::doppler::kMaxListenerSpeed);
        // Honor explicit non-zero FMOD listener velocity if the host ever provides one.
        if (listenerVel.lengthSquared() < 1.0e-4 && audio::FmodSourceTap::installed()) {
            const auto tap = audio::FmodSourceTap::snapshot();
            const spr::Vec3 fv{tap.listenerVx, tap.listenerVy, tap.listenerVz};
            if (audio::doppler::finiteVec(fv) && fv.lengthSquared() > 0.25 &&
                fv.lengthSquared() <=
                    audio::doppler::kMaxListenerSpeed * audio::doppler::kMaxListenerSpeed) {
                listenerVel = fv;
            }
        }
    }

    // Drive ALL per-source occlusion modes (Occlusion, Sound Occlusion, Occlusion
    // Lowpass, independent Occlusion Volume) and 3D Doppler Effect strictly on explicit
    // 3D world channels while in a loaded world; 2D/UI/menu sounds are never attached.
    // Keep 3D slot tracking armed across in-world toggle cycles so long-running streams
    // (such as Jukebox music discs, waterfalls, portals, and minecarts) stay at unity
    // dry passthrough when toggled off and re-engage immediately when toggled back on
    // 2, 10, or 100 times without ever needing to replay the sound. Full DSP teardown
    // runs strictly on world exit / menu entry.
    const spr::OcclusionModeFlags occModes = inputsValid
        ? features.occlusionModes()
        : spr::OcclusionModeFlags{false, false, false, false};
    const bool wantOcclusion = inputsValid && occModes.anyEnabled();
    const bool wantDoppler = inLoadedWorld && features.doppler;
    const bool rtAudioEnabled = inputsValid && features.rtAudio;
    const bool anyPerSourceActive = wantOcclusion || wantDoppler || rtAudioEnabled;
    const bool rtAudioChanged = rtAudioEnabled != wasRtAudioActive_;
    const bool trackWorldSources = audio::FmodSourceTap::installed() && inLoadedWorld;

    audio::FmodSourceOcclusion::setArmed(trackWorldSources);

    if (!trackWorldSources) {
        hadOcclusionModeSnapshot_ = false;
        wasAnyPerSourceActive_ = false;
        wasRtAudioActive_ = false;
        if (audio::FmodSourceOcclusion::status().attachedSources > 0) {
            audio::FmodSourceOcclusion::stop();
        }
        if (audio::FmodChannelTap::status().activeTaps > 0) {
            audio::FmodChannelTap::stop();
        }
    } else {
        const bool reenabledPerSource = anyPerSourceActive && !wasAnyPerSourceActive_;
        wasAnyPerSourceActive_ = anyPerSourceActive;

        if (fmodSystem != nullptr) {
            audio::FmodSourceOcclusion::setListenerKinematics(
                position, listenerVel, kinNowSec);
            static std::atomic<void*> s_adoptSystem{nullptr};
            s_adoptSystem.store(fmodSystem, std::memory_order_release);
            const auto adoptOne = +[](void* ch) noexcept {
                void* sys = s_adoptSystem.load(std::memory_order_acquire);
                if (sys == nullptr || ch == nullptr) return;
                if (audio::FmodSourceOcclusion::adoptChannel(sys, ch)) {
                    audio::FmodChannelKinematics kin{};
                    if (audio::FmodSourceTap::findChannelKinematics(ch, kin)) {
                        audio::FmodSourceOcclusion::setSourceKinematics(
                            ch, spr::Vec3{kin.x, kin.y, kin.z},
                            spr::Vec3{kin.vx, kin.vy, kin.vz},
                            kin.hasVelocity, kin.timeSeconds);
                    }
                }
            };
            audio::FmodSourceTap::drainPendingChannels(adoptOne);
            // Also re-adopt any already-playing explicit-3D stream (e.g. a music disc
            // that began before world inputs stabilized) straight from FmodChannelTap,
            // pulling its live 3D coordinates from FMOD without replaying the sound.
            if (reenabledPerSource ||
                (anyPerSourceActive &&
                 audio::FmodSourceOcclusion::status().attachedSources <
                     audio::FmodChannelTap::status().activeTaps)) {
                audio::FmodChannelTap::forEachActiveChannel(adoptOne);
            }
            audio::FmodSourceTap::drainChannelKinematics(
                [](void* ch, const audio::FmodChannelKinematics& kin) noexcept {
                    audio::FmodSourceOcclusion::setSourceKinematics(
                        ch, spr::Vec3{kin.x, kin.y, kin.z},
                        spr::Vec3{kin.vx, kin.vy, kin.vz},
                        kin.hasVelocity, kin.timeSeconds);
                });
        }

        const bool modesChanged =
            !hadOcclusionModeSnapshot_ ||
            occModes.occlusionModule != lastOcclusionModes_.occlusionModule ||
            occModes.soundOcclusion != lastOcclusionModes_.soundOcclusion ||
            occModes.occlusionLowpass != lastOcclusionModes_.occlusionLowpass ||
            occModes.occlusionVolume != lastOcclusionModes_.occlusionVolume;
        lastOcclusionModes_ = occModes;
        hadOcclusionModeSnapshot_ = true;

        if (wantOcclusion || rtAudioEnabled || rtAudioChanged) {
            // RT Audio (Beta) traces real per-source reflection paths and publishes the
            // reflected source position to FMOD's normal 3D spatializer. Update at ~20 Hz,
            // on toggles, and immediately for newly attached positioned channels.
            // The cadence is time-based: `frame % 3` only equals 20 Hz at 60 FPS and
            // silently became ~35 passes/second once the shape-box cache let devices
            // reach 100+ FPS - every pass re-spends the full 448-ray budget on the
            // game thread, so the old frame expression re-accelerated itself as the
            // device got faster. 50 ms holds the documented ~20 Hz at any frame rate.
            static double s_lastSourceUpdateSec = -1.0;
            const bool sourceUpdateDue =
                (nowSeconds - s_lastSourceUpdateSec) >= 0.05;
            if (modesChanged || reenabledPerSource || rtAudioChanged ||
                audio::FmodSourceOcclusion::hasPendingInitialOcclusion() ||
                sourceUpdateDue) {
                s_lastSourceUpdateSec = nowSeconds;
                auto config =
                    FeatureState::instance().applyTo(spr::SoundPhysicsConfig{});
                // Modern Reverb permeation stage (the video's orange rays): rays
                // through walls lose energy by wall thickness, adding muffling to
                // the direct path. Conservative by contract - a complete probe may
                // only increase existing obstruction, an incomplete one leaves it
                // unchanged, and no wet path is ever opened by this. Legacy and
                // RT Audio off keep the flag false, so the shipped mix is untouched.
                config.experimentalPermeation = rtAudioEnabled &&
                    features.reverbType == ReverbType::Modern;
                audio::FmodSourceOcclusion::update(
                    world_, config, occModes, rtAudioEnabled);
                if (havePublishedRoom_)
                    audio::FmodChannelTap::forEachActiveChannel(&publishRoomToChannel);
            }
        } else if (modesChanged) {
            // All occlusion modes toggled off: restore bit-exact unity direct gain and
            // open filter immediately without detaching live 3D channels.
            audio::FmodSourceOcclusion::clearOcclusionTargets();
            if (havePublishedRoom_)
                audio::FmodChannelTap::forEachActiveChannel(&publishRoomToChannel);
        }
        wasRtAudioActive_ = rtAudioEnabled;

        // RT Audio direction telemetry is deliberately throttled to one line per five
        // seconds (plus toggle edges). It distinguishes traced reflections, positions
        // actually forwarded to FMOD, and the reflected point in the current listener
        // frame so device logs can verify whether turning changes the heard direction.
        if (rtAudioChanged || (rtAudioEnabled && (frame % 300U) == 0U)) {
            const auto rt = audio::FmodSourceOcclusion::status();
            const auto pose = audio::FmodSourceTap::listenerPose();
            audio::hrtf::RelativePosition relative{};
            const bool relativeValid = rt.rtReflectedEvaluations > 0 &&
                audio::hrtf::toListenerSpace(
                    pose, rt.rtLastReflectedX, rt.rtLastReflectedY,
                    rt.rtLastReflectedZ, relative);
            SPZR_LOGI("SPZR RT Audio rotation: enabled={}, tracked3D={}, "
                      "reflectedSources={}, activeRedirects={}, raycasts={}, "
                      "sourceReflectionSamples={}, earlyReturns={}, lateReturns={}, "
                      "FMOD-set3D-forwards={}, positionWrites={}, listenerOrientation={}, "
                      "lastOffset={:.2f}m, reflectedWorld=({:.2f},{:.2f},{:.2f}), "
                      "listenerRelative=({:.2f},{:.2f},{:.2f})",
                      rtAudioEnabled, rt.rtTrackedSources, rt.rtReflectedEvaluations,
                      rt.rtRedirectedSources, rt.rtRaycasts, rt.rtSourceReflectionSamples,
                      rt.rtEarlyReturns, rt.rtLateReturns, rt.rtSet3DRedirects,
                      rt.rtPositionWrites, pose.hasOrientation, rt.rtLastOffsetMeters,
                      rt.rtLastReflectedX, rt.rtLastReflectedY, rt.rtLastReflectedZ,
                      relativeValid ? relative.x : 0.0f,
                      relativeValid ? relative.y : 0.0f,
                      relativeValid ? relative.z : 0.0f);
        }

        // Frame-rate 3D Doppler update + finished-channel slot reaping (zero world
        // raycasts; restores original channel base pitch immediately when Doppler is off).
        audio::FmodSourceOcclusion::updateDoppler(kinNowSec, wantDoppler);
    }

    // Ray-traced sound visualization (accessibility): rays fire outward from
    // audible sounds and mark the first surface they strike; dot size scales
    // with loudness and the class follows the FMOD sound name (mob, block,
    // ambient, music). Runs at ~5 Hz on its own 96-cast budget - it never
    // touches the room's 400-cast ceiling or the source ray budget. Dots are
    // written to the teed diagnostic log; on-screen drawing needs a future
    // verified render hook.
    // The dot pass casts up to its own 96-ray budget and its only consumer is
    // the diagnostic line below (no renderer reads the dots yet), so run it
    // every ~600 frames instead of every 12: same output cadence class as the
    // other 5 s diagnostics, a fraction of the game-thread ray cost.
    if (inputsValid && features.soundVisualization && (frame % 600U) == 0U) {
        g_vizGather.listener = position;
        g_vizGather.count = 0;
        audio::FmodChannelTap::forEachActiveChannel(&collectVizChannel);
        if (g_vizGather.count > 0) {
            // Nearest sources first so the fixed dot budget favors what the
            // player can actually hear.
            std::sort(g_vizGather.sources,
                      g_vizGather.sources + g_vizGather.count,
                      [&position](const spr::SoundVizSource& a,
                                  const spr::SoundVizSource& b) noexcept {
                          return (a.position - position).lengthSquared() <
                                 (b.position - position).lengthSquared();
                      });
            spr::SoundVizDot dots[24];
            const unsigned dotCount = spr::computeSoundVizDots(
                world_, position, g_vizGather.sources, g_vizGather.count,
                spr::SoundVizSettings{}, dots, 24);
            if (dotCount > 0) {
                char line[704];
                int off = std::snprintf(line, sizeof(line), "sound viz: %u dots",
                                        dotCount);
                const unsigned logged = std::min(dotCount, 12u);
                for (unsigned i = 0; i < logged && off > 0 &&
                                     off < static_cast<int>(sizeof(line)) - 56;
                     ++i) {
                    off += std::snprintf(
                        line + off, sizeof(line) - static_cast<std::size_t>(off),
                        " %u:(%.1f,%.1f,%.1f) r=%.2f c=%u", i,
                        dots[i].position.x, dots[i].position.y,
                        dots[i].position.z, static_cast<double>(dots[i].radius),
                        static_cast<unsigned>(dots[i].soundClass));
                }
                if (dotCount > logged && off > 0 &&
                    off < static_cast<int>(sizeof(line)) - 8) {
                    off += std::snprintf(
                        line + off, sizeof(line) - static_cast<std::size_t>(off),
                        " +%u", dotCount - logged);
                }
                SPZR_LOGI("{}", line);
            }
        }
    }

    if (!inputsValid) {
        audio::FmodSourceOcclusion::clearRtAudioRedirects();
        wasRtAudioActive_ = false;
        if (hadValidAcousticInputs_ || regionChanged) {
            hadValidAcousticInputs_ = false;
            hadOcclusionModeSnapshot_ = false;
            // World exit or dimension change: the old room is meaningless, so drop the
            // held result rather than letting a new world inherit it.
            havePublishedRoom_ = false;
            lastPublishedWet_ = 0.0f;
            roomController_.withdraw();
            // Stop new wet input immediately; AcousticPermission preserves any active
            // tail across its bounded 3 s window and fades the wet return to zero.
            audio::FmodMasterEfxBridge::clearAcoustics();
        }
        if (measurementNow >= nextMeasurement_ || regionChanged) {
            nextMeasurement_ = measurementNow + std::chrono::milliseconds(500);
            audio::FmodMasterEfxBridge::tick(fmodSystem, features.reverb, features.echo, 0.0f);
        }
        return;
    }

    if (regionChanged) {
        roomController_.withdraw();
        audio::FmodMasterEfxBridge::clearAcoustics();
    }

    // Detect large single-frame player jumps (> 16 m: /tp, death respawn, pearl) and
    // re-evaluate room acoustics immediately instead of holding the old room for 500 ms.
    const bool playerTeleported = haveLastMeasuredPos_ &&
        (position - lastMeasuredPos_).lengthSquared() > (16.0 * 16.0);
    if (haveLastMeasuredPos_ &&
        (position - lastMeasuredPos_).lengthSquared() > (48.0 * 48.0)) {
        audio::FmodSourceOcclusion::clearOcclusionTargets();
    }

    if (measurementNow >= nextMeasurement_ || regionChanged || playerTeleported ||
        !hadValidAcousticInputs_) {
        nextMeasurement_ = measurementNow + std::chrono::milliseconds(500);
        const bool firstWorldMeasurement = !hadValidAcousticInputs_;
        hadValidAcousticInputs_ = true;
        lastMeasuredPos_ = position;
        haveLastMeasuredPos_ = true;

        roomController_.setConfig(
            FeatureState::instance().applyTo(spr::SoundPhysicsConfig{}));
        // RT Audio (Beta) also selects Sabine from measured room geometry (real V/S) rather
        // than the assumed cube, so a long corridor is not voiced as a cube of its mean
        // wall distance. Off by default, so the shipped mix is untouched.
        const auto roomFeatures = FeatureState::instance().get();
        roomController_.setUseMeasuredRoomGeometry(roomFeatures.rtAudio);
        // Modern Reverb (RT Audio card): run the retained SPP room probe so its
        // early/late returns can shape the room. Legacy or RT Audio off keeps
        // the probe disabled: zero extra casts, pre-SPP baseline behavior.
        roomController_.setSppProbeEnabled(
            roomFeatures.rtAudio &&
            roomFeatures.reverbType == ReverbType::Modern &&
            roomFeatures.rtAudioMode != RtAudioMode::Spr);
        roomController_.setRayCounts(roomFeatures.effectiveRayCounts());
        // The measurement casts up to 400 game-thread rays every 500 ms. With
        // reverb, echo and RT Audio all off nothing consumes the result (the
        // EFX bridge is muted by its feature flags, per-source wet sends are
        // reverb-only, and the SPP probe is gated on RT Audio), so skip the
        // casts entirely: an invalid snapshot takes the existing standby path
        // above and the cadence re-measures within 500 ms of the first toggle.
        const bool roomConsumers = features.reverb || features.echo ||
                                   roomFeatures.rtAudio;
        // Frame-time-aware measurement: never START a 400-cast room trace in
        // a frame that is already struggling. Device log shows rain/entity
        // hiccups of 444-894 ms; stacking the trace on top turns a vanilla
        // stutter into a longer shutter. Frames at or under 100 ms keep the
        // exact cadence; a struggling frame defers the trace until the
        // interval has passed plus a 250 ms grace, so reverb staleness stays
        // bounded at interval + 250 ms even under sustained load. The held
        // snapshot replays in between so the publish/tick path keeps running
        // with the last known room.
        static double s_roomPrevSec = -1.0;
        static double s_lastRoomCallSec = -1.0;
        static spr::RoomAcousticSnapshot s_heldSnap{};
        const double roomFrameDt =
            s_roomPrevSec > 0.0 ? nowSeconds - s_roomPrevSec : 0.0;
        s_roomPrevSec = nowSeconds;
        const bool roomOverdue =
            s_lastRoomCallSec < 0.0 ||
            (nowSeconds - s_lastRoomCallSec) >=
                spr::RoomAcousticController::kDefaultIntervalSeconds + 0.25;
        spr::RoomAcousticSnapshot snap{};
        if (roomConsumers) {
            if (roomFrameDt <= 0.10 || roomOverdue) {
                s_lastRoomCallSec = nowSeconds;
                snap = roomController_.step(
                    world_, position, reinterpret_cast<std::uintptr_t>(region),
                    nowSeconds, spr::RoomAcousticController::kDefaultIntervalSeconds);
                s_heldSnap = snap;
            } else {
                snap = s_heldSnap;
            }
        }

        if (!snap.valid) {
            // The controller invalidates a measurement when it has no world yet. If a
            // room was already established, keep publishing it instead of collapsing to
            // silence - a single empty sample is not evidence that the room is gone, and
            // the next 500 ms tick re-measures anyway. Before any room has been published
            // there is nothing to hold, so the existing silent standby applies.
            if (havePublishedRoom_) {
                audio::FmodMasterEfxBridge::tick(
                    fmodSystem, features.reverb, features.echo,
                    lastPublishedWet_);
            } else {
                // No room yet: parking the reflection shape off also clears any cluster
                // left over from the previous world before the next measurement lands.
                audio::FmodMasterEfxBridge::publishReflectionShape(false, 0.0f, 0.0f, 0.0f, 0.0f);
                audio::FmodMasterEfxBridge::clearAcoustics();
                audio::FmodMasterEfxBridge::tick(
                    fmodSystem, features.reverb, features.echo, 0.0f);
                // A room that never establishes is silent reverb+echo; name
                // the consumer switches and world state every 5 s so a dead
                // room comes with its reason instead of a shrug.
                static double s_lastNoRoomLog = -1.0;
                if (nowSeconds - s_lastNoRoomLog >= 5.0) {
                    SPZR_LOGW(
                        "room: no valid measurement yet (reverb={} echo={} "
                        "rtAudio={} reverbType={} worldAvail={} pos={})",
                        features.reverb ? 1 : 0, features.echo ? 1 : 0,
                        roomFeatures.rtAudio ? 1 : 0,
                        roomFeatures.reverbType == ReverbType::Modern ? "Modern"
                                                                      : "Legacy",
                        world_.available() ? 1 : 0, havePosition ? 1 : 0);
                    s_lastNoRoomLog = nowSeconds;
                }
            }
        } else {
            // Reverb type (RT Audio card): Modern drives the EAX early-reflection
            // cluster and late delay from the measured SPP room returns; Legacy
            // publishes enabled=false, which restores the baseline loopback
            // voicing exactly. RT Audio off always publishes false regardless of
            // the stored type. An invalid probe measurement fails closed to the
            // baseline rather than shaping from stale data. Hoisted so the room
            // shape publication below can gate its material spectra on it too.
            const bool modernReverb =
                roomFeatures.rtAudio &&
                roomFeatures.reverbType == ReverbType::Modern;
            // Mode type (RT Audio card): who drives the reverb under Modern.
            // Hybrid (default) = the shipped blend (SPR evaluator authority +
            // SPP modulation). Spr = SPP probe off (see setSppProbeEnabled
            // above), so everything stays SPR. Spp = SPP ways: the probe's
            // measured RT60 replaces the evaluator decay, density follows its
            // diffuse fraction, and the echo send follows its measured port
            // visibility - the SPR evaluator still gates authorization and
            // carries the band absorption only it measures. Invalid probe
            // measurement falls back to Hybrid values.
            const bool sppAuthority =
                modernReverb && snap.spp.valid &&
                roomFeatures.rtAudioMode == RtAudioMode::Spp;
            if (sppAuthority) {
                snap.decaySeconds = std::clamp(snap.spp.decaySeconds, 0.15f, 20.0f);
                snap.density = std::clamp(
                    0.25f + 0.75f * snap.spp.diffuseFraction, 0.0f, 1.0f);
                snap.acoustics.echoSendGain *=
                    0.35f + 0.65f *
                        std::clamp(snap.spp.portVisibility, 0.0f, 1.0f);
            }
            if (snap.reverbAuthorized && snap.decaySeconds > 0.0f) {
                // Room modes (Phase 1 physics): small hard enclosures sustain
                // standing waves, so their bass rings longer than the broadband
                // T60. Strength comes from measured geometry only, and only
                // under RT Audio - Legacy/off publishes 0, which restores the
                // shipped LF decay ratios exactly.
                const float modeBoost =
                    roomFeatures.rtAudio && snap.directional.valid
                        ? spr::computeModeBoost(
                              snap.directional.characteristicSize,
                              snap.directional.meanAbsorption,
                              snap.directional.effectiveEnclosure,
                              snap.decaySeconds)
                        : 0.0f;
                // Phase 2 material spectra: the Modern probe's measured
                // diffuse fraction darkens late reverb bands (rough rooms
                // scatter HF away per bounce). Legacy/off publishes 0,
                // which restores the shipped per-band HF gains exactly.
                const float darkening =
                    modernReverb && snap.spp.valid
                        ? std::clamp(snap.spp.diffuseFraction, 0.0f, 1.0f)
                        : 0.0f;
                audio::FmodMasterEfxBridge::publishRoomShape(
                    snap.decaySeconds, snap.density, snap.gainHF, modeBoost,
                    darkening);
            }
            audio::FmodMasterEfxBridge::publishReflectionShape(
                modernReverb && snap.spp.valid,
                snap.spp.earlyVisibility, snap.spp.meanEarlyArrivalMeters,
                snap.spp.portDistanceMeters, snap.spp.portVisibility,
                snap.spp.meanLateArrivalMeters);
            audio::FmodMasterEfxBridge::publishAcoustics(snap.acoustics);
            // The per-source OpenAL renderer only forwards a channel's audio once that
            // channel has a published acoustic result. Nothing in the tree ever called
            // publishChannelAcoustics, so every per-source block was refused
            // (perSourceRendered=0, suppressed=13410 in the 12:08 device log) and the
            // whole path sat dead while the shared master bus did all the work.
            //
            // The room shape is shared, but each pre-occlusion source tap receives
            // its own current wall gain/cutoff when publishRoomToChannel runs.
            g_publishedRoomAcoustics = snap.acoustics;
            havePublishedRoom_ = true;
            lastPublishedWet_ = snap.environmentWet;
            // Periodic publish proof: Modern reverb needs rtAudio+Modern,
            // authorization and a positive decay; this line shows all of it.
            static double s_lastRoomLog = -1.0;
            if (nowSeconds - s_lastRoomLog >= 10.0) {
                SPZR_LOGW(
                    "room publish: wet={:.2f} decay={:.2f} auth={} modern={} "
                    "rtAudio={} sppValid={} mode={}",
                    snap.environmentWet, snap.decaySeconds,
                    snap.reverbAuthorized ? 1 : 0, modernReverb ? 1 : 0,
                    roomFeatures.rtAudio ? 1 : 0, snap.spp.valid ? 1 : 0,
                    roomFeatures.rtAudioMode == RtAudioMode::Hybrid
                        ? "Hybrid"
                        : roomFeatures.rtAudioMode == RtAudioMode::Spr
                              ? "SPR"
                              : "SPP");
                s_lastRoomLog = nowSeconds;
            }
            audio::FmodChannelTap::forEachActiveChannel(&publishRoomToChannel);
            audio::FmodMasterEfxBridge::tick(
                fmodSystem, features.reverb, features.echo, snap.environmentWet);

            const auto& dir = snap.directional;
            static spr::AcousticSpaceKind shownKind = spr::AcousticSpaceKind::Invalid;
            static bool shownAuth = false;
            static float shownDecay = -1.0f;
            static float shownWet = -1.0f;
            static float shownEcho = -1.0f;
            static std::uint32_t reportCounter = 0;
            ++reportCounter;
            const bool changed =
                dir.spaceKind != shownKind ||
                snap.inputAuthorized != shownAuth ||
                std::abs(snap.decaySeconds - shownDecay) > 0.08f ||
                std::abs(snap.environmentWet - shownWet) > 0.04f ||
                std::abs(snap.acoustics.echoSendGain - shownEcho) > 0.04f ||
                (reportCounter % 10U) == 0U;
            if (changed) {
                shownKind = dir.spaceKind;
                shownAuth = snap.inputAuthorized;
                shownDecay = snap.decaySeconds;
                shownWet = snap.environmentWet;
                shownEcho = snap.acoustics.echoSendGain;
                SPZR_LOGI(
                    "SPZR room: kind={} auth(in={},rev={},echo={}) "
                    "horiz(w={}/{},cliff={}/{},pairs={},span={:.1f}m,corr={:.1f}m,confirmed={:.1f}m,resolved={},rim={}/{}) "
                    "vert(ceil={}/{},unres={},h={:.1f}m,floor={}/{},fd={:.1f}m) "
                    "base(enc={:.2f},dist={:.1f}m,hit={}/{}) "
                    "shape(t60={:.2f}s,dens={:.3f},hf={:.2f}) "
                    "chord(mfp={:.1f}m) "
                    "send=({:.3f},{:.3f},{:.3f},{:.3f}) cut={:.3f} "
                    "echo(g={:.3f},d={:.3f}s,fb={:.2f}) au(rev={:.2f},echo={:.2f}) wet={:.3f} rays={} "
                    "rayAdaptive(level={},basic={},directional={},primary={})",
                    spr::spaceKindName(dir.spaceKind),
                    snap.inputAuthorized, snap.reverbAuthorized, snap.echoAuthorized,
                    static_cast<unsigned>(dir.wallHits),
                    static_cast<unsigned>(dir.wallHits + dir.wallUnresolved),
                    static_cast<unsigned>(dir.cliffHits),
                    static_cast<unsigned>(dir.wallHits + dir.wallUnresolved),
                    static_cast<unsigned>(dir.opposingWallPairs),
                    dir.minLateralSpan, dir.corridorLength,
                    dir.confirmedCorridorSpan, dir.corridorLengthFullyResolved,
                    static_cast<unsigned>(dir.horizonHits),
                    static_cast<unsigned>(dir.horizonHits + dir.horizonUnresolved),
                    static_cast<unsigned>(dir.ceilingHits),
                    static_cast<unsigned>(dir.ceilingHits + dir.ceilingUnresolved),
                    static_cast<unsigned>(dir.ceilingUnresolved),
                    dir.meanCeilingHeight,
                    static_cast<unsigned>(dir.floorHits),
                    static_cast<unsigned>(dir.floorHits + dir.floorUnresolved),
                    dir.floorDistance,
                    snap.base.probe.enclosure, snap.base.meanHitDistance,
                    snap.base.raysHit, snap.base.raysCast,
                    snap.decaySeconds, snap.density, snap.gainHF,
                    roomController_.measuredMeanFreePath(),
                    snap.acoustics.sendGain[0], snap.acoustics.sendGain[1],
                    snap.acoustics.sendGain[2], snap.acoustics.sendGain[3],
                    roomController_.lastSendCutoff(),
                    snap.acoustics.echoSendGain, snap.acoustics.echoDelay,
                    snap.acoustics.echoFeedback, dir.reverbAuthority,
                    dir.echoAuthority, snap.environmentWet,
                    snap.totalRaysCast, snap.adaptiveRayLevel, snap.base.raysCast,
                    snap.directionalPrimaryRays, snap.reflectionPrimaryRays);
            }

            // SPP (Sound Physics Perfected) probe watch: what the Modern
            // Reverb room probe measured and what it feeds the sound path -
            // the send gain modulation, the mean visible return distance used
            // for the size blend, the diffuse fraction darkening the late
            // bands, and whether the EAX reflection shape is being published.
            // Change-triggered with a 5 s fallback (same cadence as the shape
            // provider stats), so one device log shows how SPP handles the
            // sound without flooding logcat.
            const auto& spp = snap.spp;
            const bool sppBlend = modernReverb && spp.valid;
            const float sppVis = std::clamp(
                0.65f * spp.earlyVisibility + 0.35f * spp.lateVisibility, 0.0f, 1.0f);
            // Same formula the room controller applies to the sends.
            const float sppGainMod =
                (sppBlend && spp.hits > 0) ? (0.85f + 0.22f * sppVis) : 1.0f;
            static bool shownSppBlend = false;
            static unsigned shownSppHits = ~0u;
            static float shownSppEarly = -1.0f;
            static float shownSppLate = -1.0f;
            static float shownSppDecay = -1.0f;
            static float shownSppDiffuse = -1.0f;
            static float shownSppVisDist = -1.0f;
            static float shownSppPortD = -1.0f;
            static std::uint32_t sppReportCounter = 0;
            ++sppReportCounter;
            const bool sppChanged =
                sppBlend != shownSppBlend ||
                spp.hits != shownSppHits ||
                std::abs(spp.earlyVisibility - shownSppEarly) > 0.05f ||
                std::abs(spp.lateVisibility - shownSppLate) > 0.05f ||
                std::abs(spp.decaySeconds - shownSppDecay) > 0.08f ||
                std::abs(spp.diffuseFraction - shownSppDiffuse) > 0.05f ||
                std::abs(spp.meanVisibleDistance - shownSppVisDist) > 1.0f ||
                std::abs(spp.portDistanceMeters - shownSppPortD) > 1.0f ||
                (sppReportCounter % 10U) == 0U;
            if (sppChanged) {
                shownSppBlend = sppBlend;
                shownSppHits = spp.hits;
                shownSppEarly = spp.earlyVisibility;
                shownSppLate = spp.lateVisibility;
                shownSppDecay = spp.decaySeconds;
                shownSppDiffuse = spp.diffuseFraction;
                shownSppVisDist = spp.meanVisibleDistance;
                shownSppPortD = spp.portDistanceMeters;
                SPZR_LOGI(
                    "SPZR SPP: probe={} valid={} rays={} hits={} returns={} "
                    "vis(e={:.2f},l={:.2f},mix={:.2f}) gainMod={:.3f} "
                    "arr(e={:.1f}m,l={:.1f}m,vis={:.1f}m) diffuse={:.2f} "
                    "port(d={:.1f}m,vis={:.2f}) sppT60={:.2f}s reflShape={}",
                    modernReverb ? "on" : "off", spp.valid, spp.rays, spp.hits,
                    spp.visibleReturns, spp.earlyVisibility, spp.lateVisibility,
                    sppVis, sppGainMod, spp.meanEarlyArrivalMeters,
                    spp.meanLateArrivalMeters, spp.meanVisibleDistance,
                    spp.diffuseFraction, spp.portDistanceMeters, spp.portVisibility,
                    spp.decaySeconds, sppBlend ? "on" : "off");
            }
        }

        if (firstWorldMeasurement) {
            spzr::diag::flushIfDue();
        }

        const auto efx = audio::FmodMasterEfxBridge::status();
        static bool dumpedEfxState = false;
        if (efx.dspAttached && !dumpedEfxState) {
            dumpedEfxState = true;
            spzr::diag::dumpState("EFX master DSP attached");
        }
        static bool shownPerSource = false;
        if (efx.perSourceEnabled && !shownPerSource) {
            shownPerSource = true;
            const auto taps = audio::FmodChannelTap::status();
            SPZR_LOGI("per-source EFX: enabled, live={}, rendered={}, suppressed={}, dropped={}, taps={}",
                      efx.perSourceLive,
                      static_cast<unsigned long long>(efx.perSourceRendered),
                      static_cast<unsigned long long>(efx.perSourceSuppressed),
                      static_cast<unsigned long long>(efx.perSourceDropped),
                      taps.activeTaps);
        }
        static bool shownEfxAttached = false;
        if (efx.dspAttached != shownEfxAttached) {
            SPZR_LOGI("OpenAL Soft EFX master DSP {} (rate={} Hz, inPerm={}, outPerm={:.2f}, "
                      "processed={}, dryOnly={}, queueDrops={})",
                      efx.dspAttached ? "attached" : "detached", efx.sampleRate,
                      efx.inputPermitted, efx.outputPermission,
                      efx.processedBlocks, efx.dryOnlyBlocks, efx.queueOverruns);
            shownEfxAttached = efx.dspAttached;
        }
    }
}

RuntimeState BedrockRuntime::state() const noexcept {
    RuntimeState s;
    s.hookInstalled = hookInstalled_.load(std::memory_order_acquire);
    s.worldAvailable = world_.available();
    s.haveListener = haveListener_.load(std::memory_order_acquire);
    s.listener = {listenerX_.load(std::memory_order_relaxed),
                  listenerY_.load(std::memory_order_relaxed),
                  listenerZ_.load(std::memory_order_relaxed)};
    s.frames = frames_.load(std::memory_order_relaxed);
    return s;
}

} // namespace sprbedrock::bedrock
