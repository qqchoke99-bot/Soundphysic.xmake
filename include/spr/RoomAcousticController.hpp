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
    // Wet envelope below this reads as silence in the mix (-24 dB) and is not ramped
    // from zero when a real room is established on the next measurement.
    static constexpr float kSilenceFloor = 0.06f;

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
        openReverbStreak_ = 0;
        openEchoStreak_ = 0;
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
        RoomAcousticSnapshot fresh = evaluateImmediate(world, listener, dt, moved);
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
            openReverbStreak_ = 0;
            openEchoStreak_ = 0;
        }
        RoomAcousticSnapshot fresh = evaluateImmediate(world, listener, dt, moved);
        lastListener_ = listener;
        return fresh;
    }

    // Send cutoff applied on the last update (band 0). Diagnostic only: it lets the room
    // log show whether the cavern roll-off engaged, since send GAIN says nothing about it.
    float lastSendCutoff() const noexcept { return lastSendCutoff_; }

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
                                           float dt, double movedDistance) noexcept {
        RoomAcousticSnapshot out;

        // 1. Original SPR spherical environment probe (32 Fibonacci rays, 48 m).
        RaycastSettings raySettings{};
        out.base = measureEnvironment(world, listener, raySettings);
        if (!probeIsSane(out.base.probe)) {
            return withdraw();
        }

        // 2. Additive high-density directional probe (24 horiz + 24 upper + 21 ceil + 21 floor).
        out.directional = measureDirectionalRoom(world, listener);
        if (!out.directional.valid) {
            return withdraw();
        }
        out.base.probe.listenerUnderwater = out.directional.listenerUnderwater;

        // 3. Additive SPP Stage 1 multi-bounce visibility & enhanced Sabine (24 primary rays).
        out.spp = measureSppRoom(world, listener, out.base, &out.directional);

        // 4. Original SPR 4-band + echo evaluator (24 primary rays x 2 bounces).
        SoundPhysicsConfig evalConfig = config_;
        evalConfig.environmentEvaluationRayCount = 24;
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
        const float surfaceHardness = std::clamp(1.0f - dir.meanAbsorption, 0.08f, 0.98f);

        // Cross-validate irregular underground cave enclosures against the 32-ray 3D
        // spherical probe and 24-ray SPP visibility. Requires verified structural walls
        // AND structural upper rims (so forests/foliage stay strictly 0) plus sealed 3D
        // enclosure with confirmed overhead rock (so open-sky canyons are untouched),
        // preventing momentary ceiling-angle dips on jagged cave ledges or stacked caves.
        const bool verified3dCave =
            dir.wallCoverage >= 0.55f &&
            dir.lateralEnclosure >= 0.45f &&
            out.base.probe.enclosure >= 0.78f &&
            out.base.probe.openSky <= 0.28f &&
            (dir.zenithHit || dir.ceilingCoverage >= 0.22f);
        float revAuth = std::clamp(dir.reverbAuthority, 0.0f, 1.0f);
        if (verified3dCave) {
            const float caveFloorAuth =
                0.78f *
                detail::smoothstep01(0.72f, 0.96f, out.base.probe.enclosure) *
                detail::smoothstep01(0.45f, 0.86f, dir.lateralEnclosure) *
                (0.55f + 0.45f * surfaceHardness);
            revAuth = std::max(revAuth, std::clamp(caveFloorAuth, 0.0f, 0.92f));
        }
        const float echoAuth = std::clamp(dir.echoAuthority, 0.0f, 1.0f);

        AcousticSpaceKind effectiveKind = dir.spaceKind;
        if (verified3dCave &&
            effectiveKind != AcousticSpaceKind::LargeCavern &&
            effectiveKind != AcousticSpaceKind::EnclosedRoom &&
            effectiveKind != AcousticSpaceKind::Tunnel) {
            const bool isBigCave =
                dir.meanLateralSpan >= 32.0f || dir.meanWallDistance >= 19.0f ||
                dir.characteristicSize >= 22.0f;
            effectiveKind = isBigCave ? AcousticSpaceKind::LargeCavern
                                      : AcousticSpaceKind::EnclosedRoom;
        }

        // SPP early/late return visibility modulates perceived clarity smoothly
        // around unity without replacing the base SPR band distribution.
        const float sppVis =
            std::clamp(0.65f * spp.earlyVisibility + 0.35f * spp.lateVisibility, 0.0f, 1.0f);
        const float sppGainMod = (spp.hits > 0) ? (0.85f + 0.22f * sppVis) : 1.0f;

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

            if (effectiveKind == AcousticSpaceKind::LargeCavern &&
                out.base.probe.enclosure < 0.55f) {
                // Large cavern beyond 48 m: long-range directional Sabine (96 m walls +
                // 128 m roof) captures the full 3D cavity span (up to 30.0 s); align SPP's
                // single-sided ray radius (2*r = full span) so both estimators agree.
                if (sppDecay > 0.02f && dirDecay > 0.02f) {
                    const float spanSpp =
                        std::clamp(2.0f * sppDecay, 0.0f, kMaxReverbDecaySeconds);
                    targetDecay = 0.72f * dirDecay + 0.28f * std::max(spanSpp, dirDecay);
                } else {
                    targetDecay = std::max(dirDecay, sppDecay);
                }
            } else {
                float num = 0.0f, den = 0.0f;
                if (baseDecay > 0.02f) { num += 0.30f * baseDecay; den += 0.30f; }
                if (dirDecay > 0.02f)  { num += 0.50f * dirDecay;  den += 0.50f; }
                if (sppDecay > 0.02f)  { num += 0.20f * sppDecay;  den += 0.20f; }
                targetDecay = den > 0.0f ? (num / den) : std::max(dirDecay, baseDecay);
            }

            // Physical archetype ceilings prevent open-sided spaces from developing
            // unrealistic indoor cathedral tails, while full enclosed rooms and massive
            // subterranean caverns scale freely all the way up to 30.0 s.
            if (effectiveKind == AcousticSpaceKind::Shelter) {
                targetDecay = std::clamp(targetDecay, 0.14f, 0.55f);
            } else if (effectiveKind == AcousticSpaceKind::Canyon) {
                targetDecay = std::clamp(targetDecay, 0.20f, 1.35f);
            } else if (effectiveKind == AcousticSpaceKind::Tunnel) {
                targetDecay = std::clamp(targetDecay, 0.22f, 5.50f);
            } else if (dir.listenerUnderwater) {
                targetDecay = std::clamp(targetDecay, 0.12f, 0.35f);
            } else {
                targetDecay = std::clamp(targetDecay, 0.14f, kMaxReverbDecaySeconds);
            }

            // Characteristic size -> OpenAL EFX modal density.
            float sizeMetres = dir.characteristicSize;
            const float baseSize = characteristicSizeFor(out.base.probe);
            if (baseSize > 0.5f && effectiveKind != AcousticSpaceKind::LargeCavern) {
                sizeMetres = 0.40f * baseSize + 0.60f * sizeMetres;
            }
            if (spp.valid && spp.meanVisibleDistance > 0.5f) {
                sizeMetres = 0.75f * sizeMetres + 0.25f * spp.meanVisibleDistance;
            }
            if (effectiveKind == AcousticSpaceKind::Tunnel && dir.minLateralSpan > 0.0f) {
                // A tunnel's acoustic size is NOT its cross-section. Modal density sets the
                // echo spacing of the tail, and what you actually hear in a bore is a
                // train of axial returns arriving every round-trip length, not the 1 m
                // width of the corridor.
                //
                // This used to be `minLat * 1.6` clamped to [2.5, 18] m regardless of
                // length, i.e. a 121-block tunnel was rendered as a 2.5 m closet. That is
                // where "wet but no reverb" came from: density collapsed to 0.00 (OpenAL's
                // minimum modal density, so all taps pile into one short cluster) while
                // environmentWet still read 0.69. The wet was there; the tail behind it was
                // one diffuse blob ~0.2 s long.
                //
                // Weighting the axial extent by 0.45 keeps a bore recognisably tighter than
                // a room of the same length - a 1x2 straight tube is a flatter, more
                // specular space than a 121 m hall - while letting it open up with depth.
                const float crossSection = std::clamp(dir.minLateralSpan * 1.6f, 2.5f, 18.0f);
                const float axialBody =
                    std::clamp(0.45f * dir.corridorLength, crossSection, 55.0f);
                sizeMetres = std::max(crossSection, axialBody);
            }
            targetDensity = densityForSize(sizeMetres);
            // Medium and large enclosed rooms/caves benefit from fuller FDN delay-line
            // spacing in OpenAL Soft's EAX reverb so the tail blooms warmly rather than
            // collapsing to minimum modal density (0.01).
            if (effectiveKind == AcousticSpaceKind::EnclosedRoom ||
                effectiveKind == AcousticSpaceKind::LargeCavern) {
                const float fullness = detail::smoothstep01(7.0f, 36.0f, sizeMetres);
                targetDensity = std::clamp(std::max(targetDensity, 0.08f + 0.68f * fullness),
                                           0.0f, 1.0f);
            }

            // Material + distance air HF damping (large stone caverns naturally absorb
            // harsh upper treble over long free paths, preventing shrill buildup).
            const float distHfLoss =
                std::clamp(sizeMetres / 190.0f, 0.0f, 0.28f);
            targetGainHF = dir.listenerUnderwater
                ? 0.15f
                : std::clamp(1.0f - dir.meanAbsorption * 0.55f - distHfLoss, 0.22f, 0.96f);

            // Start from original SPR 4-band gains, modulated by directional & SPP geometry.
            const float reverbScale = std::clamp(config_.reverbGain, 0.0f, 2.0f);
            for (std::size_t b = 0; b < 4; ++b) {
                const float g = std::clamp(
                    eval.sendGain[b] * revAuth * sppGainMod, 0.0f, 1.0f);
                targetSend[b] = g;
                targetCutoff[b] = std::clamp(
                    0.55f * eval.sendCutoff[b] + 0.45f * targetGainHF, 0.15f, 1.0f);
            }

            // Cavern HF roll-off: make long tails darken instead of ringing broadband.
            //
            // Reported as "in a big cave the reverb keeps its pitch; other mods bring the
            // pitch down". EAX reverb has no pitch control, so the audible effect in those
            // mods is spectral: their wet is much darker than the dry, so the tail reads as
            // a lower register. This mod had none of it - the send cutoff reaching the
            // reverberator measured 0.55*1.0 + 0.45*targetGainHF ~ 0.92 in a stone cavern,
            // i.e. transparent, and the decay was broadband, so the tail kept the tone of
            // whatever was hit.
            //
            // MUST run after the loop above assigns targetCutoff; it is a min(), not a
            // replacement, so the band-to-band shape is preserved and only the ceiling
            // comes down. (This was first written BEFORE that loop and silently
            // overwritten on the next statement, which is why the shipped build measured
            // no darkening at all - see the 08:06 device log where hf stayed 0.65-0.81.)
            //
            // Gated on space kind, not just decay. Tunnels and rooms are therefore
            // untouched by construction, not by a threshold that a long stone hall might
            // sneak past. Only LargeCavern darkens.
            //
            // Calibrated on the rendered tail by measuring brightness (HF minus LF energy)
            // against send cutoff: 0.40 -> +0.3 dB, 0.25 -> +0.7 dB, 0.15 -> +1.6 dB,
            // 0.10 -> +2.4 dB, 0.06 -> +4.7 dB, 0.04 -> +6.3 dB, 0.025 -> +9.4 dB,
            // 0.012 -> +15.3 dB. The lever is the INPUT filter: per-band DECAY_HFRATIO was
            // tried first and measured dead here (an 80% swing moved the balance 0.5 dB).
            //
            // Two ramps, because the requirement grows with the cave:
            //   * cavernDarken (1.2..3.2 s) reaches the roll-off. The old 1.6..4.5 s ramp
            //     was still only 29% open at the 25th-percentile cave in the 08:06 log
            //     (t60 2.63 s), so a quarter of real caves barely darkened at all.
            //   * deepDarken (3.5..9.0 s) takes the floor deeper afterwards. This is what
            //     "still too soft in very big caves" was: the 0.04 clamp saturated the
            //     lever at t60 >= 5.0 s, so every cave from 5.0 s to the largest logged
            //     13.1 s got the identical +5.8 dB while subjective need kept climbing.
            //     Now 4.0 s -> ~0.037, 5.1 s -> ~0.025, 8 s -> ~0.013, 13 s -> 0.012.
            if (effectiveKind == AcousticSpaceKind::LargeCavern) {
                const float cavernDarken = detail::smoothstep01(1.2f, 3.2f, targetDecay);
                if (cavernDarken > 0.0f) {
                    // The darkening has to come from the MULTIPLIER. An earlier version put
                    // the deep ramp in a max() floor, which cannot work: max() raises the
                    // value, i.e. it is a safety minimum that CAPS how dark the tail may
                    // get. Driving the floor from decay therefore made big caves LIGHTER,
                    // and the multiply result (~0.036) sat above the whole floor range
                    // (0.012..0.028) so it never even bound. Both bugs are why +6 dB and
                    // +9 dB were both described as "still too soft".
                    //
                    // Now size drives how much of the base cutoff is removed:
                    //   amount     = 0.900 + 0.015 * deepDarken      (90% .. 91.5%)
                    //   darkCutoff = 1 - amount * cavernDarken       (multiplier, monotonic)
                    // Against the ~0.90 base cutoff that is roughly:
                    //   3.2 s -> 0.090 (+3.2 dB)     8.0 s -> 0.079 (+3.6 dB)
                    //   5.2 s -> 0.086 (+3.3 dB)    13 s+  -> 0.076 (+3.7 dB)
                    //
                    // Intentionally SUBTLE. Four earlier settings bracket the usable
                    // window from both sides: +2.4 dB was "too soft" against SPR-like
                    // darkness, while +17 dB then +9 dB were both "the pitch goes down but
                    // far too much". A single global tail filter cannot be dark enough to
                    // satisfy the first complaint and mild enough to satisfy the second, so
                    // this sits where the cave still settles darker than a house without
                    // changing its tone. Real per-source tone is the per-source work.
                    // The 0.004 clamp below is a safety net only.
                    const float deepDarken = detail::smoothstep01(3.5f, 9.0f, targetDecay);
                    const float amount = 0.900f + 0.015f * deepDarken;
                    const float darkCutoff = 1.0f - amount * cavernDarken;
                    for (std::size_t b = 0; b < 4; ++b) {
                        targetCutoff[b] = std::max(targetCutoff[b] * darkCutoff, 0.004f);
                    }
                }
            }

            // Additive geometric floor across bands so:
            //   * huge caverns (> 48 m) drive long reverb bands 2 & 3 smoothly,
            //   * enclosed rooms and medium caves produce warm, natural spatial tail,
            //   * cave mouths / irregular alcoves keep smooth proportional multi-band
            //     continuity instead of collapsing to near-zero sends,
            //   * narrow tunnels keep crisp early/mid stone reflections,
            //   * shelters contribute only soft early bands 0 & 1 (zero booming band 3).
            const float baseEnergy =
                std::clamp(revAuth * (0.48f + 0.52f * surfaceHardness) * sppGainMod * reverbScale,
                           0.0f, 1.0f);

            switch (effectiveKind) {
                case AcousticSpaceKind::LargeCavern:
                    targetSend[0] = std::max(targetSend[0], 0.30f * baseEnergy);
                    targetSend[1] = std::max(targetSend[1], 0.58f * baseEnergy);
                    targetSend[2] = std::max(targetSend[2], 0.82f * baseEnergy);
                    targetSend[3] = std::max(targetSend[3], 0.94f * baseEnergy);
                    break;
                case AcousticSpaceKind::EnclosedRoom: {
                    const float largeMix =
                        detail::smoothstep01(6.5f, 24.0f, std::max(dir.characteristicSize, sizeMetres));
                    targetSend[0] = std::max(targetSend[0], (0.76f - 0.34f * largeMix) * baseEnergy);
                    targetSend[1] = std::max(targetSend[1], (0.82f - 0.16f * largeMix) * baseEnergy);
                    targetSend[2] = std::max(targetSend[2], (0.50f + 0.30f * largeMix) * baseEnergy);
                    targetSend[3] = std::max(targetSend[3], (0.20f + 0.62f * largeMix) * baseEnergy);
                    break;
                }
                case AcousticSpaceKind::Tunnel:
                    targetSend[0] = std::max(targetSend[0], 0.80f * baseEnergy);
                    targetSend[1] = std::max(targetSend[1], 0.74f * baseEnergy);
                    targetSend[2] = std::max(targetSend[2], 0.50f * baseEnergy);
                    targetSend[3] = std::min(targetSend[3], 0.26f * baseEnergy);
                    break;
                case AcousticSpaceKind::Canyon:
                    targetSend[0] = std::min(targetSend[0], 0.24f * baseEnergy);
                    targetSend[1] = std::max(targetSend[1], 0.48f * baseEnergy);
                    targetSend[2] = std::max(targetSend[2], 0.54f * baseEnergy);
                    targetSend[3] = std::min(targetSend[3], 0.30f * baseEnergy);
                    break;
                case AcousticSpaceKind::Shelter:
                    targetSend[0] = std::max(targetSend[0], 0.50f * baseEnergy);
                    targetSend[1] = std::max(targetSend[1], 0.26f * baseEnergy);
                    targetSend[2] = std::min(targetSend[2], 0.10f * baseEnergy);
                    targetSend[3] = 0.0f;
                    break;
                default:
                    // Smooth proportional multi-band floor across cave mouths, doorways,
                    // and transitional enclosures so sends never collapse to ~0.006.
                    targetSend[0] = std::max(targetSend[0], 0.52f * baseEnergy);
                    targetSend[1] = std::max(targetSend[1], 0.58f * baseEnergy);
                    targetSend[2] = std::max(targetSend[2], 0.36f * baseEnergy);
                    targetSend[3] = std::max(targetSend[3], 0.16f * baseEnergy);
                    break;
            }

            // Asymmetric early-vs-late balance across decay times up to 30.0 s:
            // OpenAL Soft's LateReverb already applies sqrt(1 - a^2) DensityGain to
            // normalize integrated FDN energy across T60, whereas EarlyReflections does
            // not. Gently moderating early bands (0..1) prevents close-slap bloat while
            // keeping late tail bands (2..3) full and lush so decay tails stay clearly
            // audible throughout multi-second to 30-second reverberation.
            const float earlyComp = std::clamp(
                1.0f / std::sqrt(1.0f + 0.28f * std::max(0.0f, targetDecay - 1.15f)),
                0.60f, 1.0f);
            const float lateComp = std::clamp(
                1.0f / std::sqrt(1.0f + 0.08f * std::max(0.0f, targetDecay - 1.80f)),
                0.76f, 1.0f);
            const std::array<float, 4> bandComp{
                earlyComp, 0.60f * earlyComp + 0.40f * lateComp, lateComp, lateComp};
            float sendPowerSum = 0.0f;
            for (std::size_t b = 0; b < 4; ++b) {
                targetSend[b] = std::clamp(targetSend[b] * bandComp[b], 0.0f, 0.92f);
                sendPowerSum += targetSend[b] * targetSend[b];
            }
            const float maxSendNorm =
                std::clamp(1.22f * lateComp * std::min(reverbScale, 1.35f), 0.95f, 1.36f);
            const float sendNorm = std::sqrt(sendPowerSum);
            if (sendNorm > maxSendNorm && sendNorm > 1.0e-5f) {
                const float normScale = maxSendNorm / sendNorm;
                for (float& g : targetSend) g *= normScale;
            }

            if (effectiveKind == AcousticSpaceKind::Shelter) {
                targetWet = std::clamp((0.10f + 0.52f * revAuth) * std::min(reverbScale, 1.25f),
                                       0.0f, 0.28f);
            } else if (effectiveKind == AcousticSpaceKind::Canyon) {
                targetWet = std::clamp((0.14f + 0.56f * revAuth) * std::min(reverbScale, 1.25f),
                                       0.0f, 0.50f);
            } else {
                // Preserve full, audible decay-tail presence in rooms and long caverns
                // while keeping the overall wet envelope balanced and continuous.
                const float longCaveTrim =
                    1.0f - 0.16f * detail::smoothstep01(1.6f, 7.5f, targetDecay);
                targetWet = std::clamp(
                    (0.22f + 0.56f * revAuth) * longCaveTrim * std::min(reverbScale, 1.35f),
                    0.0f, 0.76f);
            }
        } else {
            targetCutoff.fill(1.0f);
        }

        // Blend discrete Echo a gentle step louder (~+4 dB vs 0.1.9.4) so canyon, cliff,
        // gallery, and distant cave-wall reflections are easy to notice while staying
        // natural, unclipped, and comfortably beneath diffuse cave reverb.
        float targetEchoSend = 0.0f;
        float echoDelay = 0.12f;
        float echoLrDelay = 0.09f;
        float echoDamping = 0.70f;
        float echoFeedback = 0.0f;
        float echoSpread = -0.35f;

        if (echoAuth > 0.0f) {
            const float geoSend = std::clamp(0.38f * echoAuth, 0.0f, 0.27f);
            const float sprSend = std::clamp(eval.echoSendGain * echoAuth, 0.0f, 0.22f);
            targetEchoSend = std::max(geoSend, sprSend);
            // Inside large enclosed caves, keep echo perceptible as a distant wall bounce.
            //
            // This used to be trimmed hard - 0.72 falling to 0.55 as T60 grew - to keep the
            // discrete repeat ">= 8 dB below the diffuse tail". Combined with the bridge's
            // send gain that put the authorised echo around -27 dB in exactly the spaces
            // that authorise it, i.e. inaudible under a tail that plays at full level for
            // the same 0.7-1.6 s: the "echo=true but I hear nothing" report.
            //
            // Masking, not level, is the real problem: OpenAL's Echo effect caps its tap at
            // AL_ECHO_MAX_DELAY = 0.207 s, so a cavern whose T60 is 0.7-1.6 s buries the
            // repeat no matter how loud it is. Gating echo to spaces whose tail is short
            // enough for a 0.21 s tap to land outside it is therefore the honest fix; the
            // trim only needs to keep it from dominating.
            // Only raise the level where the tap can actually be perceived. In a long-tail
            // space a louder repeat is just more mud under the tail, so those keep the
            // original conservative trim.
            const bool tapEscapesTheTail = targetDecay <= 0.60f;
            if (effectiveKind == AcousticSpaceKind::LargeCavern ||
                effectiveKind == AcousticSpaceKind::EnclosedRoom) {
                const float caveEchoTrim = tapEscapesTheTail
                    ? 0.95f * (1.0f - 0.10f * detail::smoothstep01(2.2f, 12.0f, targetDecay))
                    : 0.72f * (1.0f - 0.18f * detail::smoothstep01(2.2f, 12.0f, targetDecay));
                targetEchoSend *= caveEchoTrim;
            }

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
            const float distAirDamp = std::clamp(dir.echoDistance / 155.0f, 0.0f, 0.21f);
            echoDamping = std::clamp(0.53f + 0.30f * dir.meanAbsorption + distAirDamp,
                                     0.53f, 0.89f);
            echoFeedback = std::clamp(dir.echoFeedbackTarget * 1.08f, 0.08f, 0.29f);
            echoSpread = (dir.opposingWallPairs >= 4 || dir.opposingCliffPairs >= 4) ? -0.50f : -0.30f;
        }

        // Smooth room-to-room and doorway transitions continuously:
        //   * Stepping gradually across a cave gap or just past a doorway glides smoothly
        //     instead of abruptly cutting smoothedWet_/smoothedSend_ to zero on one tick.
        //   * Sustained open air (>= 3 consecutive open samples or moving >= 12 m into an
        //     open meadow) closes input cleanly to exact 0.0 while AcousticPermission in
        //     the EFX worker continues letting existing tails ring out naturally.
        const bool rawOpenReverb = (revAuth <= 0.0f);
        const bool rawOpenEcho = (echoAuth <= 0.0f);
        const bool gradualStep = std::isfinite(movedDistance) && movedDistance < 12.0;

        if (!hasState_) {
            smoothedWet_ = targetWet;
            smoothedDecay_ = targetDecay;
            smoothedDensity_ = targetDensity;
            smoothedGainHF_ = targetGainHF;
            smoothedSend_ = targetSend;
            smoothedEchoSend_ = targetEchoSend;
            smoothedEchoDelay_ = echoDelay;
            smoothedEchoLrDelay_ = echoLrDelay;
            openReverbStreak_ = rawOpenReverb ? 1 : 0;
            openEchoStreak_ = rawOpenEcho ? 1 : 0;
            hasState_ = true;
        } else {
            if (rawOpenReverb) {
                if (openReverbStreak_ < 250) ++openReverbStreak_;
                if (gradualStep && openReverbStreak_ <= 2 && smoothedWet_ > 0.03f) {
                    // Natural release across transient gaps / immediate doorway exit;
                    // preserve room decay/density shape so the fading tail never warps.
                    smoothedWet_ = smoothValue(smoothedWet_, 0.0f, dt, 0.30f, 0.42f);
                    float maxRem = 0.0f;
                    for (std::size_t b = 0; b < 4; ++b) {
                        smoothedSend_[b] =
                            smoothValue(smoothedSend_[b], 0.0f, dt, 0.28f, 0.40f);
                        if (smoothedSend_[b] < 0.012f) smoothedSend_[b] = 0.0f;
                        maxRem = std::max(maxRem, smoothedSend_[b]);
                    }
                    if (smoothedWet_ < 0.03f || maxRem <= 0.0f) {
                        smoothedWet_ = 0.0f;
                        smoothedDecay_ = 0.0f;
                        smoothedDensity_ = 0.0f;
                        smoothedGainHF_ = 1.0f;
                        smoothedSend_.fill(0.0f);
                    }
                } else {
                    smoothedWet_ = 0.0f;
                    smoothedDecay_ = 0.0f;
                    smoothedDensity_ = 0.0f;
                    smoothedGainHF_ = 1.0f;
                    smoothedSend_.fill(0.0f);
                }
            } else {
                openReverbStreak_ = 0;
                // Entering from silence must not fade in from zero.
                //
                // This used to run the normal exponential crossfade whatever the state
                // was, so walking through a doorway that the geometry had already
                // authorised (revAuth jumps to ~1.0 one step inside) still ramped the wet
                // envelope up from 0.0 with a 0.42 s rise on wet and 0.30 s on every send
                // band. Measured on a 15x15 house at the shipped 4.317 m/s walk speed that
                // is 1.5 m (2.5 steps) to half level and 4.1 m (6.8 steps) to 90% - the
                // "it takes 4-5 steps for the reverb to happen" report.
                //
                // A real room's diffuse field establishes within a single mean free path
                // once you are past the door jamb, so on the open -> enclosed edge the
                // envelope is committed on the first authorised measurement. The rise is
                // still not instantaneous in the mix: FmodMasterEfxBridge keeps its own
                // 80 ms send smoothing and AcousticPermission keeps its 50 ms attack, so
                // there is no click - just no artificial multi-step delay either.
                // The threshold must not be exact zero. Just outside or in the door jamb
                // the probe already authorises a whisper-thin envelope (measured wet
                // 0.012 at ~0.6 m out), and latching on that value is what kept the real
                // rise on the slow path. Anything below kSilenceFloor is inaudible in the
                // wet mix (-24 dB), so treat it as silence and commit on the first
                // measurement that actually establishes the room.
                const bool enteringFromSilence = smoothedWet_ <= kSilenceFloor;
                // Rise fast, fall slow. A room's diffuse field is established within a
                // few tens of milliseconds once the listener is past the aperture, so a
                // slow rise is not "realistic" - it is only a de-zipper. Falls keep their
                // long constants because a decaying tail genuinely takes its T60 to go.
                smoothedWet_ = enteringFromSilence
                    ? targetWet
                    : smoothValue(smoothedWet_, targetWet, dt, 0.14f, 0.88f);
                smoothedDecay_ = smoothedDecay_ > 0.02f
                    ? smoothValue(smoothedDecay_, targetDecay, dt, 0.18f, 0.72f)
                    : targetDecay;
                smoothedDensity_ = smoothedDensity_ > 0.02f
                    ? smoothValue(smoothedDensity_, targetDensity, dt, 0.18f, 0.65f)
                    : targetDensity;
                smoothedGainHF_ = smoothValue(smoothedGainHF_, targetGainHF, dt, 0.34f, 0.55f);
                for (std::size_t b = 0; b < 4; ++b) {
                    smoothedSend_[b] = enteringFromSilence
                        ? targetSend[b]
                        : smoothValue(smoothedSend_[b], targetSend[b], dt, 0.12f, 0.65f);
                    if (smoothedSend_[b] < 1.0e-4f) smoothedSend_[b] = 0.0f;
                }
                if (smoothedWet_ < 1.0e-3f) smoothedWet_ = 0.0f;
            }

            if (rawOpenEcho) {
                if (openEchoStreak_ < 250) ++openEchoStreak_;
                if (gradualStep && openEchoStreak_ <= 2 && smoothedEchoSend_ > 0.015f) {
                    smoothedEchoSend_ = smoothValue(smoothedEchoSend_, 0.0f, dt, 0.30f, 0.40f);
                    if (smoothedEchoSend_ < 0.015f) smoothedEchoSend_ = 0.0f;
                } else {
                    smoothedEchoSend_ = 0.0f;
                }
            } else {
                openEchoStreak_ = 0;
                const bool wasSilent = smoothedEchoSend_ <= 1.0e-4f;
                smoothedEchoSend_ =
                    smoothValue(smoothedEchoSend_, targetEchoSend, dt, 0.32f, 0.48f);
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
        // Publish the send cutoff actually applied, so the diagnostic log can show whether
        // the cavern roll-off engaged. Without this the log only carries send GAIN, and the
        // darkening was invisible to any test that didn't record with a microphone.
        lastSendCutoff_ = targetCutoff[0];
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
            out.decaySeconds = std::clamp(smoothedDecay_, 0.10f, kMaxReverbDecaySeconds);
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
    float lastSendCutoff_ = 1.0f;   // diagnostic: band-0 send cutoff actually applied
    std::array<float, 4> smoothedSend_{};
    float smoothedEchoSend_ = 0.0f;
    float smoothedEchoDelay_ = 0.12f;
    float smoothedEchoLrDelay_ = 0.09f;
    std::uint8_t openReverbStreak_ = 0;
    std::uint8_t openEchoStreak_ = 0;
};

} // namespace sprbedrock::spr
