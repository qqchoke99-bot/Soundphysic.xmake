// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "spr/SoundPhysicsConfig.hpp"
#include "spr/BlockMaterials.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace sprbedrock::spr {

struct Vec3 {
    double x = 0.0, y = 0.0, z = 0.0;
    Vec3 operator+(Vec3 b) const noexcept { return {x + b.x, y + b.y, z + b.z}; }
    Vec3 operator-(Vec3 b) const noexcept { return {x - b.x, y - b.y, z - b.z}; }
    Vec3 operator*(double s) const noexcept { return {x * s, y * s, z * s}; }
    double dot(Vec3 b) const noexcept { return x * b.x + y * b.y + z * b.z; }
    double lengthSquared() const noexcept { return dot(*this); }
    double length() const noexcept;
    Vec3 normalized() const noexcept;
};

struct BlockPos { int x = 0, y = 0, z = 0; };

// Bedrock adapter implements these queries from a game-thread-built immutable
// snapshot. No implementation may call a live game/world object on the audio thread.
struct RayHit {
    bool hit = false;
    Vec3 point{};
    Vec3 normal{}; // unit axis normal from the collision shape
    BlockPos block{};
};

class IBlockWorld {
public:
    virtual ~IBlockWorld() = default;
    // Distinguishes a real clear path from a world query that could not be performed.
    virtual bool queriesAvailable() const noexcept { return true; }
    virtual RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept = 0;
    // Unified per-block acoustic profile. Existing adapters retain their behavior via
    // this default; Bedrock can override it once stable block identity is available.
    virtual MaterialAcoustics acousticsAt(BlockPos block) const noexcept {
        MaterialAcoustics value;
        value.reflectivity = reflectivity(block);
        value.absorption = occlusion(block);
        value.fluid = water(block);
        return value;
    }
    // Ray-collision-specific profile lookup. Bedrock overrides this to emit one
    // diagnostic record for each actual hit; other worlds use their normal lookup.
    virtual MaterialAcoustics acousticsAtRayHit(BlockPos block, Vec3 rayFrom,
                                                 Vec3 rayTo) const noexcept {
        (void)rayFrom;
        (void)rayTo;
        return acousticsAt(block);
    }
    virtual float occlusion(BlockPos block) const noexcept = 0;
    virtual float reflectivity(BlockPos block) const noexcept = 0;
    virtual bool sturdyFace(BlockPos block, Vec3 outwardNormal) const noexcept = 0;
    virtual bool water(BlockPos block) const noexcept = 0;
};

struct SoundInput {
    Vec3 source{};
    Vec3 listener{};
    bool relative = false;
    bool blockCategory = false;
    bool ambient = false;
    bool voiceChat = false;
    bool listenerUnderwater = false;
    float directGainScale = 1.0f;
    float sourceMaxDistance = 64.0f;
};

struct AcousticResult {
    bool evaluated = false;
    bool redirected = false;
    Vec3 effectiveSource{};
    double occlusion = 0.0;
    float directGain = 1.0f;
    float directCutoff = 1.0f;
    float airAbsorption = 1.0f;
    // Distinct OpenAL EFX Echo send, derived only from traced reflections that
    // have a clear return path to the listener. This is not an EAX reverb band.
    float echoSendGain = 0.0f;
    float echoDelay = 0.10f;
    float echoLrDelay = 0.08f;
    float echoDamping = 0.65f;
    float echoFeedback = 0.0f;
    float echoSpread = -0.35f;
    float echoEnergy = 0.0f;
    float echoWetDb = -80.0f;
    // RT Audio per-source early return. These are zero unless a fresh path is
    // measured and a pre-existing per-source wet send has authorized it.
    float rtEarlySendGain = 0.0f;
    float rtEarlyDelaySeconds = 0.0f;
    std::array<float, 4> sendGain{};
    std::array<float, 4> sendCutoff{1.0f, 1.0f, 1.0f, 1.0f};
    std::array<float, 4> bounceReflectivity{};
    std::uint32_t occlusionRayCount = 0;
    std::uint32_t environmentRayCount = 0;
    std::uint32_t blockHitCount = 0;
    std::uint32_t sharedAirspaceCount = 0;
};

// Explicit feature-mode switches covering all SPZR occlusion controls:
//  - occlusionModule  ("Occlusion" card)
//  - soundOcclusion   ("Sound Occlusion" sub-toggle: multi-wall transmission loss)
//  - occlusionLowpass ("Occlusion Lowpass" sub-toggle: 2-pole frequency muffling)
//  - occlusionVolume  ("Occlusion Volume" independent EFX module: obstructed loudness)
struct OcclusionModeFlags {
    bool occlusionModule = true;
    bool soundOcclusion = true;
    bool occlusionLowpass = true;
    bool occlusionVolume = true;

    constexpr bool soundOcclusionEnabled() const noexcept {
        return occlusionModule && soundOcclusion;
    }
    constexpr bool lowpassEnabled() const noexcept {
        return occlusionModule && occlusionLowpass;
    }
    constexpr bool volumeEnabled() const noexcept {
        return occlusionVolume;
    }
    constexpr bool anyEnabled() const noexcept {
        return soundOcclusionEnabled() || lowpassEnabled() || volumeEnabled();
    }
};

struct DirectOcclusionResult {
    bool evaluated = false;
    double occlusion = 0.0;
    float wallCutoff = 1.0f;
    float lowpassCutoff = 1.0f;
    float directGain = 1.0f;
    float directCutoff = 1.0f;
    std::uint32_t rayCount = 0;
};

// Portable port of upstream SoundPhysics.evaluateEnvironment/calculateOcclusion/
// runOcclusion/ReflectedAudio. Platform world access and OpenAL calls are separate.
class AcousticEvaluator final {
public:
    static AcousticResult evaluate(const IBlockWorld& world,
                                   const SoundPhysicsConfig& config,
                                   const SoundInput& input) noexcept;

    // Lightweight per-source direct obstruction evaluation (zero environment bounce
    // rays) honoring every independent/combined SPZR occlusion toggle.
    static DirectOcclusionResult evaluateDirectOcclusion(
        const IBlockWorld& world,
        const SoundPhysicsConfig& config,
        const SoundInput& input,
        OcclusionModeFlags modes) noexcept;
};

} // namespace sprbedrock::spr
