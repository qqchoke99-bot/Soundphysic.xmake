#pragma once

// Single authoritative room-acoustics controller for SPZR.
//
// Additively combines three measurements against any IBlockWorld:
//   1. Original SPR spherical probe + 4-band AcousticEvaluator (preserved intact).
//   2. Additive DirectionalRoomAnalysis (separate horizontal walls/corridor, upper-
//      horizon rim, vertical ceiling coverage/height, and downward floor distance).
//   3. Additive SPP Stage 1 multi-bounce visibility + enhanced Sabine T60 adapter
//      (Copyright (c) 2025 RedLifeDev, MIT; see assets/SPP-LICENSE.txt).
//
// Produces one validated, finite acoustic output that owns master environmentWet,
// EFX room shape (decay/density/gainHF), 4-band reverb sends, and echo parameters.
// Zero heap allocations; deterministic; portable across Android 26.52 and host tests.

#include "spr/AcousticEvaluator.hpp"
#include "spr/DirectionalRoomAnalysis.hpp"
#include "spr/EnvironmentProbe.hpp"
#include "spr/EnvironmentRaycaster.hpp"
#include "spr/SoundPhysicsConfig.hpp"
#include "spr/SppRoomMeasurement.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace sprbedrock::spr {

struct RoomAcousticSnapshot {
    bool valid = false;
    bool updatedThisStep = false;
    bool inputAuthorized = false;
    bool reverbAuthorized = false;
    bool echoAuthorized = false;

    AcousticResult acoustics{};
    float environmentWet = 0.0f;
    float decaySeconds = 0.0f;
    float density = 0.0f;
    float gainHF = 1.0f;

    // Raw sub-measurements retained for diagnostics and regression verification.
    RaycastMeasurement base{};
    DirectionalRoomAnalysis directional{};
    SppRoomMeasurement spp{};
    std::uint32_t totalRaysCast = 0;
};

class RoomAcousticController final {
public:
    static constexpr double kDefaultIntervalSeconds = 0.50;
    static constexpr double kTeleportResetDistance = 32.0;

    RoomAcousticController() noexcept = default;
    explicit RoomAcousticController(const SoundPhysicsConfig& config) noexcept
        : config_(config) {}

    void setConfig(const SoundPhysicsConfig& config) noexcept {
        config_ = config;
    }
    const SoundPhysicsConfig& config() const noexcept { return config_; }
    const RoomAcousticSnapshot& lastSnapshot() const noexcept { return snapshot_; }

    void reset() noexcept {
        hasState_ = false;
        hasTiming_ = false;
        lastUpdateSeconds_ = 0.0;
        lastRegionToken_ = 0;
        lastListener_ = {};
        smoothedWet_ = 0.0f;
        smoothedDecay_ = 0.0f;
        smoothedDensity_ = 0.0f;
        smoothedGainHF_ = 1.0f;
        smoothedSend_.fill(0.0f);
        smoothedEchoSend_ = 0.0f;
        smoothedEchoDelay_ = 0.10f;
        smoothedEchoLrDelay_ = 0.08f;
        snapshot_ = RoomAcousticSnapshot{};
    }

    // Withdraws world permission (world unload, main menu, null region/player).
    RoomAcousticSnapshot withdraw() noexcept {
        reset();
        return snapshot_;
    }

    // Periodic controller step. Re-measures when `intervalSeconds` has elapsed, when
    // no prior measurement exists, when `regionToken` changed (dimension/world swap),
    // or when the listener teleported far enough that cached geometry is obsolete.
    RoomAcousticSnapshot step(const IBlockWorld& world, Vec3 listener,
                              std::uintptr_t regionToken, double nowSeconds,
                              double intervalSeconds = kDefaultIntervalSeconds) noexcept {
        if (!isFiniteVec(listener) || !std::isfinite(nowSeconds) || regionToken == 0) {
            return withdraw();
        }
        const double safeInterval =
            std::isfinite(intervalSeconds) ? std::clamp(intervalSeconds, 0.05, 5.0)
                                           : kDefaultIntervalSeconds;

        const bool regionChanged = hasState_ && regionToken != lastRegionToken_;
        const bool clockRegressed = hasTiming_ && nowSeconds < lastUpdateSeconds_;
        const double moved = hasState_ ? (listener - lastListener_).length() : 0.0;
        const bool teleported = hasState_ && (!std::isfinite(moved) || moved >= kTeleportResetDistance);

        if (regionChanged || clockRegressed || teleported) {
            reset();
        }

        if (hasTiming_ && (nowSeconds - lastUpdateSeconds_) < safeInterval) {
            RoomAcousticSnapshot cached = snapshot_;
            cached.updatedThisStep = false;
            return cached;
        }

        const float dt = hasTiming_
            ? static_cast<float>(std::clamp(nowSeconds - lastUpdateSeconds_, 0.05, 2.0))
            : static_cast<float>(safeInterval);
        RoomAcousticSnapshot fresh = evaluateImmediate(world, listener, dt);
        lastRegionToken_ = regionToken;
        lastListener_ = listener;
        lastUpdateSeconds_ = nowSeconds;
        hasTiming_ = true;
        return fresh;
    }

    // Immediate measurement (usable directly in unit/geometry tests without sleeping).
    RoomAcousticSnapshot evaluateNow(const IBlockWorld& world, Vec3 listener,
                                     float dtSeconds = 0.50f) noexcept {
        if (!isFiniteVec(listener)) return withdraw();
        const float dt = std::isfinite(dtSeconds) ? std::clamp(dtSeconds, 0.05f, 5.0f) : 0.50f;
        const double moved = hasState_ ? (listener - lastListener_).length() : 0.0;
        if (hasState_ && (!std::isfinite(moved) || moved >= kTeleportResetDistance)) {
            hasState_ = false;
        }
        RoomAcousticSnapshot fresh = evaluateImmediate(world, listener, dt);
        lastListener_ = listener;
        return fresh;
    }

private:
    static bool isFiniteVec(Vec3 v) noexcept {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) &&
               std::abs(v.x) < 3.0e7 && std::abs(v.y) < 8192.0 && std::abs(v.z) < 3.0e7;
    }

    static float smoothValue(float current, float target, float dt,
                             float riseTau, float fallTau) noexcept {
        const float tau = target >= current ? riseTau : fallTau;
        const float alpha = tau > 0.0f ? (1.0f - std::exp(-dt / tau)) : 1.0f;
        const float next = current + (target - current) * std::clamp(alpha, 0.0f, 1.0f);
        return std::isfinite(next) ? next : 0.0f;
    }

    RoomAcousticSnapshot evaluateImmediate(const IBlockWorld& world, Vec3 listener,
                                           float dt) noexcept {
        RoomAcousticSnapshot out;

        // 1. Original SPR spherical environment probe (24 rays, 48 m).
        RaycastSettings raySettings{};
        out.base = measureEnvironment(world, listener, raySettings);
        if (!probeIsSane(out.base.probe)) {
            return withdraw();
        }

        // 2. Additive separate horizontal, upper-horizon, ceiling & floor probe (30 rays).
        out.directional = measureDirectionalRoom(world, listener);
        if (!out.directional.valid) {
            return withdraw();
        }
        out.base.probe.listenerUnderwater = out.directional.listenerUnderwater;

        // 3. Additive SPP Stage 1 reflection/visibility & enhanced Sabine adapter.
        out.spp = measureSppRoom(world, listener, out.base, &out.directional);

        // 4. Original SPR 4-band + echo evaluator using wall-clear probe source offset.
        SoundPhysicsConfig evalConfig = config_;
        evalConfig.environmentEvaluationRayCount = 16;
        evalConfig.environmentEvaluationRayBounces = 2;
        evalConfig.evaluateAmbientSounds = true;
        const Vec3 probeSource = listener + out.directional.clearProbeOffset;
        SoundInput input{};
        input.source = probeSource;
        input.listener = listener;
        input.ambient = true;
        input.sourceMaxDistance = 64.0f;
        AcousticResult eval = AcousticEvaluator::evaluate(world, evalConfig, input);
        sanitizeResult(eval, listener);

        out.totalRaysCast = out.base.raysCast + out.directional.raysCast +
                            out.spp.rays + out.spp.visibilityRays +
                            eval.environmentRayCount;

        const auto& dir = out.directional;
        const auto& spp = out.spp;
        const float revAuth = std::clamp(dir.reverbAuthority, 0.0f, 1.0f);
        const float echoAuth = std::clamp(dir.echoAuthority, 0.0f, 1.0f);
        const float surfaceHardness = std::clamp(1.0f - dir.meanAbsorption, 0.08f, 0.98f);

        // SPP early/late return visibility modulates perceived clarity smoothly
        // around unity without replacing the base SPR band distribution.
        const float sppVis =
            std::clamp(0.65f * spp.earlyVisibility + 0.35f * spp.lateVisibility, 0.0f, 1.0f);
        const float sppGainMod = (spp.hits > 0) ? (0.82f + 0.28f * sppVis) : 1.0f;

        // Blend room decay (T60) across original SPR Sabine, directional aperture-Sabine,
        // and SPP enhanced Sabine.
        float targetDecay = 0.0f;
        float targetDensity = 0.0f;
        float targetGainHF = 1.0f;
        float targetWet = 0.0f;
        std::array<float, 4> targetSend{0.0f, 0.0f, 0.0f, 0.0f};
        std::array<float, 4> targetCutoff = eval.sendCutoff;

        if (revAuth > 0.0f) {
            const float baseDecay = sabineDecaySeconds(out.base.probe);
            const float dirDecay = dir.sabineDecaySeconds;
            const float sppDecay = spp.valid ? spp.decaySeconds : 0.0f;

            if (dir.spaceKind == AcousticSpaceKind::LargeCavern &&
                out.base.probe.enclosure < 0.55f) {
                // Large cavern beyond 48 m: favor long-range directional + SPP Sabine.
                const float wDir = 0.62f;
                const float wSpp = sppDecay > 0.02f ? 0.38f : 0.0f;
                const float wSum = wDir + wSpp;
                targetDecay = (wDir * dirDecay + wSpp * sppDecay) / wSum;
            } else {
                float num = 0.0f, den = 0.0f;
                if (baseDecay > 0.02f) { num += 0.30f * baseDecay; den += 0.30f; }
                if (dirDecay > 0.02f)  { num += 0.45f * dirDecay;  den += 0.45f; }
                if (sppDecay > 0.02f)  { num += 0.25f * sppDecay;  den += 0.25f; }
                targetDecay = den > 0.0f ? (num / den) : dirDecay;
            }

            // Physical archetype ceilings prevent open-sided spaces from developing
            // unrealistic indoor cathedral tails.
            if (dir.spaceKind == AcousticSpaceKind::Shelter) {
                targetDecay = std::clamp(targetDecay, 0.14f, 0.55f);
            } else if (dir.spaceKind == AcousticSpaceKind::Canyon) {
                targetDecay = std::clamp(targetDecay, 0.20f, 1.25f);
            } else if (dir.spaceKind == AcousticSpaceKind::Tunnel) {
                targetDecay = std::clamp(targetDecay, 0.22f, 2.80f);
            } else if (dir.listenerUnderwater) {
                targetDecay = std::clamp(targetDecay, 0.12f, 0.35f);
            } else {
                targetDecay = std::clamp(targetDecay, 0.14f, 14.0f);
            }

            // Characteristic size -> OpenAL EFX modal density.
            float sizeMetres = dir.characteristicSize;
            const float baseSize = characteristicSizeFor(out.base.probe);
            if (baseSize > 0.5f && dir.spaceKind != AcousticSpaceKind::LargeCavern) {
                sizeMetres = 0.40f * baseSize + 0.60f * sizeMetres;
            }
            if (spp.valid && spp.meanVisibleDistance > 0.5f) {
                sizeMetres = 0.75f * sizeMetres + 0.25f * spp.meanVisibleDistance;
            }
            if (dir.spaceKind == AcousticSpaceKind::Tunnel && dir.minLateralSpan > 0.0f) {
                // Tunnels keep compact cross-sectional modal spacing with moderate axial body.
                sizeMetres = std::clamp(dir.minLateralSpan * 1.6f, 2.5f, 18.0f);
            }
            targetDensity = densityForSize(sizeMetres);
            // Medium and large enclosed rooms/caves benefit from fuller FDN delay-line
            // spacing in OpenAL Soft's EAX reverb so the tail blooms warmly rather than
            // collapsing to minimum modal density (0.01).
            if (dir.spaceKind == AcousticSpaceKind::EnclosedRoom ||
                dir.spaceKind == AcousticSpaceKind::LargeCavern) {
                const float fullness = detail::smoothstep01(7.0f, 36.0f, sizeMetres);
                targetDensity = std::clamp(std::max(targetDensity, 0.08f + 0.68f * fullness),
                                           0.0f, 1.0f);
            }

            // Material + distance air HF damping.
            const float distHfLoss =
                std::clamp(sizeMetres / 260.0f, 0.0f, 0.22f);
            targetGainHF = dir.listenerUnderwater
                ? 0.15f
                : std::clamp(1.0f - dir.meanAbsorption * 0.55f - distHfLoss, 0.22f, 0.98f);

            // Start from original SPR 4-band gains, modulated by directional & SPP geometry.
            const float reverbScale = std::clamp(config_.reverbGain, 0.0f, 2.0f);
            float maxEvalBand = 0.0f;
            for (std::size_t b = 0; b < 4; ++b) {
                const float g = std::clamp(
                    eval.sendGain[b] * revAuth * sppGainMod, 0.0f, 1.0f);
                targetSend[b] = g;
                maxEvalBand = std::max(maxEvalBand, g);
                targetCutoff[b] = std::clamp(
                    0.55f * eval.sendCutoff[b] + 0.45f * targetGainHF, 0.15f, 1.0f);
            }

            // Additive geometric floor across bands so:
            //   * huge caverns (> 48 m) drive all 4 reverb bands richly (especially 2 & 3),
            //   * enclosed rooms and medium caves produce lush, clearly audible spatial tail,
            //   * narrow tunnels keep crisp early/mid stone reflections,
            //   * shelters contribute only soft early bands 0 & 1 (zero booming band 3).
            const float baseEnergy =
                std::clamp(revAuth * (0.48f + 0.52f * surfaceHardness) * sppGainMod * reverbScale,
                           0.0f, 1.0f);

            switch (dir.spaceKind) {
                case AcousticSpaceKind::LargeCavern:
                    targetSend[0] = std::max(targetSend[0], 0.36f * baseEnergy);
                    targetSend[1] = std::max(targetSend[1], 0.68f * baseEnergy);
                    targetSend[2] = std::max(targetSend[2], 0.92f * baseEnergy);
                    targetSend[3] = std::max(targetSend[3], 1.00f * baseEnergy);
                    break;
                case AcousticSpaceKind::EnclosedRoom: {
                    const float largeMix =
                        detail::smoothstep01(6.5f, 24.0f, dir.characteristicSize);
                    targetSend[0] = std::max(targetSend[0], (0.78f - 0.24f * largeMix) * baseEnergy);
                    targetSend[1] = std::max(targetSend[1], (0.85f - 0.05f * largeMix) * baseEnergy);
                    targetSend[2] = std::max(targetSend[2], (0.54f + 0.40f * largeMix) * baseEnergy);
                    targetSend[3] = std::max(targetSend[3], (0.22f + 0.68f * largeMix) * baseEnergy);
                    break;
                }
                case AcousticSpaceKind::Tunnel:
                    targetSend[0] = std::max(targetSend[0], 0.85f * baseEnergy);
                    targetSend[1] = std::max(targetSend[1], 0.78f * baseEnergy);
                    targetSend[2] = std::max(targetSend[2], 0.54f * baseEnergy);
                    targetSend[3] = std::min(targetSend[3], 0.28f * baseEnergy);
                    break;
                case AcousticSpaceKind::Canyon:
                    targetSend[0] = std::min(targetSend[0], 0.26f * baseEnergy);
                    targetSend[1] = std::max(targetSend[1], 0.52f * baseEnergy);
                    targetSend[2] = std::max(targetSend[2], 0.58f * baseEnergy);
                    targetSend[3] = std::min(targetSend[3], 0.34f * baseEnergy);
                    break;
                case AcousticSpaceKind::Shelter:
                    targetSend[0] = std::max(targetSend[0], 0.52f * baseEnergy);
                    targetSend[1] = std::max(targetSend[1], 0.28f * baseEnergy);
                    targetSend[2] = std::min(targetSend[2], 0.10f * baseEnergy);
                    targetSend[3] = 0.0f;
                    break;
                default:
                    // Gentle entrance / partial-cover transitional blend.
                    if (maxEvalBand < 0.18f * baseEnergy) {
                        targetSend[0] = std::max(targetSend[0], 0.45f * baseEnergy);
                        targetSend[1] = std::max(targetSend[1], 0.40f * baseEnergy);
                    }
                    break;
            }

            for (float& g : targetSend) g = std::clamp(g, 0.0f, 1.0f);
            if (dir.spaceKind == AcousticSpaceKind::Shelter) {
                targetWet = std::clamp((0.10f + 0.55f * revAuth) * std::min(reverbScale, 1.25f),
                                       0.0f, 0.28f);
            } else if (dir.spaceKind == AcousticSpaceKind::Canyon) {
                targetWet = std::clamp((0.14f + 0.62f * revAuth) * std::min(reverbScale, 1.25f),
                                       0.0f, 0.52f);
            } else {
                targetWet = std::clamp((0.22f + 0.66f * revAuth) * std::min(reverbScale, 1.35f),
                                       0.0f, 0.88f);
            }
        } else {
            targetCutoff.fill(1.0f);
        }

        // Blend discrete Echo conservatively so it stays a realistic, warm, distortion-free
        // distant reflection sitting beneath the diffuse reverb tail rather than masking it.
        float targetEchoSend = 0.0f;
        float echoDelay = 0.12f;
        float echoLrDelay = 0.09f;
        float echoDamping = 0.72f;
        float echoFeedback = 0.0f;
        float echoSpread = -0.35f;

        if (echoAuth > 0.0f) {
            const float geoSend = std::clamp(0.40f * echoAuth, 0.0f, 0.30f);
            const float sprSend = std::clamp(eval.echoSendGain * echoAuth, 0.0f, 0.24f);
            targetEchoSend = std::max(geoSend, sprSend);

            // Acoustic round-trip time t = 2d / c (c = 343 m/s), clamped to OpenAL EFX Echo.
            const float physDelay =
                std::clamp((2.0f * dir.echoDistance) / 343.0f, 0.065f, 0.207f);
            const float physLrDelay =
                std::clamp((2.0f * dir.echoSpreadDistance) / 343.0f, 0.055f, 0.360f);
            if (eval.echoSendGain > 0.02f) {
                echoDelay = std::clamp(0.30f * eval.echoDelay + 0.70f * physDelay, 0.060f, 0.207f);
                echoLrDelay = std::clamp(0.30f * eval.echoLrDelay + 0.70f * physLrDelay, 0.050f, 0.360f);
            } else {
                echoDelay = physDelay;
                echoLrDelay = physLrDelay;
            }
            const float distAirDamp = std::clamp(dir.echoDistance / 160.0f, 0.0f, 0.22f);
            echoDamping = std::clamp(0.56f + 0.32f * dir.meanAbsorption + distAirDamp,
                                     0.55f, 0.90f);
            echoFeedback = std::clamp(dir.echoFeedbackTarget, 0.07f, 0.28f);
            echoSpread = (dir.opposingWallPairs >= 2 || dir.opposingCliffPairs >= 2) ? -0.50f : -0.30f;
        }

        // Smooth room-to-room transitions across steps while snapping cleanly to zero
        // when the listener reaches genuinely open non-reflective space (the audio
        // bridge's AcousticPermission preserves already-generated EFX tails for up to
        // 3 s + 200 ms fade without letting new outdoor sounds feed the reverb).
        const bool rawOpenReverb = (revAuth <= 0.0f);
        const bool rawOpenEcho = (echoAuth <= 0.0f);

        if (!hasState_) {
            smoothedWet_ = targetWet;
            smoothedDecay_ = targetDecay;
            smoothedDensity_ = targetDensity;
            smoothedGainHF_ = targetGainHF;
            smoothedSend_ = targetSend;
            smoothedEchoSend_ = targetEchoSend;
            smoothedEchoDelay_ = echoDelay;
            smoothedEchoLrDelay_ = echoLrDelay;
            hasState_ = true;
        } else {
            if (rawOpenReverb) {
                smoothedWet_ = 0.0f;
                smoothedDecay_ = 0.0f;
                smoothedDensity_ = 0.0f;
                smoothedGainHF_ = 1.0f;
                smoothedSend_.fill(0.0f);
            } else {
                smoothedWet_ = smoothValue(smoothedWet_, targetWet, dt, 0.30f, 0.38f);
                smoothedDecay_ = smoothedDecay_ > 0.02f
                    ? smoothValue(smoothedDecay_, targetDecay, dt, 0.35f, 0.45f)
                    : targetDecay;
                smoothedDensity_ = smoothValue(smoothedDensity_, targetDensity, dt, 0.35f, 0.45f);
                smoothedGainHF_ = smoothValue(smoothedGainHF_, targetGainHF, dt, 0.30f, 0.35f);
                for (std::size_t b = 0; b < 4; ++b) {
                    smoothedSend_[b] =
                        smoothValue(smoothedSend_[b], targetSend[b], dt, 0.28f, 0.36f);
                    if (smoothedSend_[b] < 1.0e-4f) smoothedSend_[b] = 0.0f;
                }
                if (smoothedWet_ < 1.0e-3f) smoothedWet_ = 0.0f;
            }

            if (rawOpenEcho) {
                smoothedEchoSend_ = 0.0f;
            } else {
                const bool wasSilent = smoothedEchoSend_ <= 1.0e-4f;
                smoothedEchoSend_ =
                    smoothValue(smoothedEchoSend_, targetEchoSend, dt, 0.30f, 0.36f);
                smoothedEchoDelay_ = wasSilent
                    ? echoDelay
                    : smoothValue(smoothedEchoDelay_, echoDelay, dt, 0.85f, 0.85f);
                smoothedEchoLrDelay_ = wasSilent
                    ? echoLrDelay
                    : smoothValue(smoothedEchoLrDelay_, echoLrDelay, dt, 0.85f, 0.85f);
                if (smoothedEchoSend_ < 1.0e-4f) smoothedEchoSend_ = 0.0f;
            }
        }

        AcousticResult finalAcoustics{};
        finalAcoustics.evaluated = true;
        finalAcoustics.effectiveSource = probeSource;
        finalAcoustics.directGain = 1.0f;
        finalAcoustics.directCutoff = 1.0f;
        finalAcoustics.airAbsorption = std::clamp(eval.airAbsorption, 0.0f, 10.0f);
        finalAcoustics.sendGain = smoothedSend_;
        finalAcoustics.sendCutoff = targetCutoff;
        finalAcoustics.echoSendGain = smoothedEchoSend_;
        finalAcoustics.echoEnergy = smoothedEchoSend_;
        finalAcoustics.echoDelay = smoothedEchoSend_ > 0.0f ? smoothedEchoDelay_ : echoDelay;
        finalAcoustics.echoLrDelay = smoothedEchoSend_ > 0.0f ? smoothedEchoLrDelay_ : echoLrDelay;
        finalAcoustics.echoDamping = echoDamping;
        finalAcoustics.echoFeedback = smoothedEchoSend_ > 0.0f ? echoFeedback : 0.0f;
        finalAcoustics.echoSpread = echoSpread;
        finalAcoustics.occlusion = 0.0f;
        finalAcoustics.bounceReflectivity = eval.bounceReflectivity;
        finalAcoustics.environmentRayCount = eval.environmentRayCount;
        finalAcoustics.blockHitCount = eval.blockHitCount;
        finalAcoustics.sharedAirspaceCount = eval.sharedAirspaceCount;

        float maxRev = 0.0f;
        for (float g : finalAcoustics.sendGain) maxRev = std::max(maxRev, g);
        out.reverbAuthorized = (smoothedWet_ > 1.0e-4f && maxRev > 1.0e-4f && smoothedDecay_ > 0.05f);
        out.echoAuthorized = (finalAcoustics.echoSendGain > 1.0e-4f);
        if (!out.reverbAuthorized) {
            finalAcoustics.sendGain.fill(0.0f);
            out.environmentWet = 0.0f;
            out.decaySeconds = 0.0f;
            out.density = 0.0f;
            out.gainHF = 1.0f;
        } else {
            out.environmentWet = std::clamp(smoothedWet_, 0.0f, 0.88f);
            out.decaySeconds = std::clamp(smoothedDecay_, 0.10f, 20.0f);
            out.density = std::clamp(smoothedDensity_, 0.0f, 1.0f);
            out.gainHF = std::clamp(smoothedGainHF_, 0.0f, 1.0f);
        }
        if (!out.echoAuthorized) {
            finalAcoustics.echoSendGain = 0.0f;
            finalAcoustics.echoFeedback = 0.0f;
        }

        out.acoustics = finalAcoustics;
        out.inputAuthorized = out.reverbAuthorized || out.echoAuthorized;
        out.valid = true;
        out.updatedThisStep = true;
        snapshot_ = out;
        return out;
    }

    static void sanitizeResult(AcousticResult& r, Vec3 fallbackPos) noexcept {
        if (!isFiniteVec(r.effectiveSource)) r.effectiveSource = fallbackPos;
        r.directGain = std::isfinite(r.directGain) ? std::clamp(r.directGain, 0.0f, 1.0f) : 1.0f;
        r.directCutoff =
            std::isfinite(r.directCutoff) ? std::clamp(r.directCutoff, 0.0f, 1.0f) : 1.0f;
        r.airAbsorption =
            std::isfinite(r.airAbsorption) ? std::clamp(r.airAbsorption, 0.0f, 10.0f) : 1.0f;
        for (std::size_t i = 0; i < r.sendGain.size(); ++i) {
            r.sendGain[i] =
                std::isfinite(r.sendGain[i]) ? std::clamp(r.sendGain[i], 0.0f, 1.0f) : 0.0f;
            r.sendCutoff[i] =
                std::isfinite(r.sendCutoff[i]) ? std::clamp(r.sendCutoff[i], 0.0f, 1.0f) : 1.0f;
        }
        r.echoSendGain =
            std::isfinite(r.echoSendGain) ? std::clamp(r.echoSendGain, 0.0f, 1.0f) : 0.0f;
        r.echoDelay =
            std::isfinite(r.echoDelay) ? std::clamp(r.echoDelay, 0.001f, 0.207f) : 0.10f;
        r.echoLrDelay =
            std::isfinite(r.echoLrDelay) ? std::clamp(r.echoLrDelay, 0.0f, 0.404f) : 0.08f;
        r.echoDamping =
            std::isfinite(r.echoDamping) ? std::clamp(r.echoDamping, 0.0f, 0.99f) : 0.65f;
        r.echoFeedback =
            std::isfinite(r.echoFeedback) ? std::clamp(r.echoFeedback, 0.0f, 0.95f) : 0.0f;
        r.echoSpread =
            std::isfinite(r.echoSpread) ? std::clamp(r.echoSpread, -1.0f, 1.0f) : -0.35f;
    }

    SoundPhysicsConfig config_{};
    RoomAcousticSnapshot snapshot_{};
    bool hasState_ = false;
    bool hasTiming_ = false;
    double lastUpdateSeconds_ = 0.0;
    std::uintptr_t lastRegionToken_ = 0;
    Vec3 lastListener_{};
    float smoothedWet_ = 0.0f;
    float smoothedDecay_ = 0.0f;
    float smoothedDensity_ = 0.0f;
    float smoothedGainHF_ = 1.0f;
    std::array<float, 4> smoothedSend_{};
    float smoothedEchoSend_ = 0.0f;
    float smoothedEchoDelay_ = 0.12f;
    float smoothedEchoLrDelay_ = 0.09f;
};

} // namespace sprbedrock::spr
