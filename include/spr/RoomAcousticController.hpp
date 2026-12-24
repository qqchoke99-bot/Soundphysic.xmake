#pragma once

#include "spr/RayMasterSettings.hpp"
#include "spr/AdaptiveRayBudget.hpp"
#include "spr/RoomRayBudget.hpp"

// Single authoritative room-acoustics controller for SPZR.
//
// Combines the original and directional measurements against any IBlockWorld:
//   1. Original SPR spherical probe + 4-band AcousticEvaluator (preserved intact).
//   2. Additive DirectionalRoomAnalysis (separate horizontal walls/corridor, upper-
//      horizon rim, vertical ceiling coverage/height, and downward floor distance).
//   3. Optional SPP multi-bounce visibility stage (Modern Reverb, opt-in via
//      setSppProbeEnabled): fills snapshot.spp and applies its visibility gain
//      modulation and size blend. Off by default = Legacy behavior, byte-for-byte
//      the pre-SPP room path.
//
// Produces one validated, finite acoustic output that owns master environmentWet,
// EFX room shape (decay/density/gainHF), 4-band reverb sends, and echo parameters.
// Zero heap allocations; deterministic; portable across Android 26.52 and host tests.

#include "spr/AcousticEvaluator.hpp"
#include "spr/DirectionalRoomAnalysis.hpp"
#include "spr/EnvironmentProbe.hpp"
#include "spr/EnvironmentRaycaster.hpp"
#include "spr/SoundPhysicsConfig.hpp"
#include "spr/ChordMeanFreePath.hpp"
#include "spzr/Log.hpp"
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
    unsigned adaptiveRayLevel = 0;
    unsigned directionalPrimaryRays = 0;
    unsigned reflectionPrimaryRays = 0;
};

class RoomAcousticController final {
public:
    static constexpr double kDefaultIntervalSeconds = 0.50;
    static constexpr double kTeleportResetDistance = 32.0;
    // Wet envelope below this reads as silence in the mix (-24 dB) and is not ramped
    // from zero when a real room is established on the next measurement.
    static constexpr float kSilenceFloor = 0.06f;
    // Measurements this close after a region swap are allowed to report "no world yet"
    // without being treated as a confirmed open sky.
    static constexpr std::uint8_t kEmptyWorldStreakLimit = 2;

    RoomAcousticController() noexcept = default;
    explicit RoomAcousticController(const SoundPhysicsConfig& config) noexcept
        : config_(config) {}

    void setConfig(const SoundPhysicsConfig& config) noexcept {
        config_ = config;
    }
    const SoundPhysicsConfig& config() const noexcept { return config_; }

    void setRayCounts(RayCounts counts) noexcept { rayCounts_ = clampRayCounts(counts); }
    RayCounts rayCounts() const noexcept { return rayCounts_; }

    // RT Audio (Beta): select Sabine decay computed from the measured spans (real V/S)
    // instead of the assumed-cube V/S. Off by default so the shipped mix is unchanged;
    // the runtime flips this from the RT Audio toggle.
    void setUseMeasuredRoomGeometry(bool enabled) noexcept {
        useMeasuredRoomGeometry_ = enabled;
    }
    bool useMeasuredRoomGeometry() const noexcept { return useMeasuredRoomGeometry_; }

    // Modern Reverb (RT Audio card): run the retained SPP multi-bounce room
    // probe and blend its visibility/size evidence into this measurement.
    // Off by default: Legacy keeps the pre-SPP room path and zero extra casts.
    void setSppProbeEnabled(bool enabled) noexcept { sppProbeEnabled_ = enabled; }
    bool sppProbeEnabled() const noexcept { return sppProbeEnabled_; }
    const RoomAcousticSnapshot& lastSnapshot() const noexcept { return snapshot_; }

    // RT Audio (Beta): the measured mean free path (4V/S) from the diffuse chord walk.
    // 0 until the walk has produced something.
    float measuredMeanFreePath() const noexcept { return chordPaths_.meanFreePath(); }

    void reset() noexcept {
        hasState_ = false;
        hasTiming_ = false;
        emptyWorldStreak_ = 0;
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
        // The chord walk is measured geometry: it belongs to the region that produced it.
        // Keeping it across a dimension change would voice the new place with the old one's
        // volume until the samples happened to wash out.
        chordPaths_.reset();
        chordAnchorValid_ = false;
        chordFastTicksLeft_ = 0;
        lastChordDecay_ = 0.0f;
        adaptiveRayBudget_.reset();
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
        RoomRayBudget budget(world);
        const auto withdrawExhausted = [&]() noexcept {
            // Keep cost history across withdrawal so repeated exhausted attempts
            // can reduce the next measurement rather than restarting at full cost.
            auto history = adaptiveRayBudget_;
            auto result = withdraw();
            adaptiveRayBudget_ = history;
            adaptiveRayBudget_.observe(budget.casts());
            return result;
        };
        // Reserve 50 calls for optional chord walks. In dense geometry each directional
        // ray may need a second check and each primary path up to six calls. These
        // heuristic allocates primaries against 350 calls when possible. At high
        // starting counts the worst case can exceed that estimate; the hard guard
        // discards an exhausted measurement and repeated exhaustion reduces sampling.
        // User values remain configured maxima.
        const auto adaptive = adaptiveRayBudget_.apply(rayCounts_);
        const unsigned basic = adaptive.basic;
        const unsigned directional = adaptive.directional;
        // Primary is figured against the CONFIGURED maxima, never the
        // adaptive-reduced counts: handing the freed budget back to primary
        // inverts the hysteresis - level up shrinks basic/dir, the freed room
        // raises primary (device log spzr-log-2: primary=10 at level 0 but
        // primary=19 at level 2), the eval stage then costs far more, it
        // exhausts the 400-cast budget, the withdraw observes costly, and the
        // level rises again. The controller pins at level 2 in a permanent
        // eval-exhausted loop and reverb never publishes another indoor
        // measurement. Against the configured maxima the freed budget goes
        // back to the room (stages get cheaper as the level rises), which is
        // the direction the hysteresis was designed to run.
        const auto configured = clampRayCounts(rayCounts_);
        const unsigned reserved =
            configured.basic + 2u * configured.directional + 18u;
        const unsigned stageBudget = RoomRayBudget::kLimit - 50u;
        const unsigned available = reserved < stageBudget ? stageBudget - reserved : 0u;
        const unsigned primary = std::min(adaptive.primary, std::max(8u, available / 12u));

        out.adaptiveRayLevel = adaptiveRayBudget_.level();
        out.directionalPrimaryRays = directional;
        out.reflectionPrimaryRays = primary;

        // Rate-limited withdraw reason: a room that never publishes must
        // name why - on device and in host test logs alike. Every 8th
        // withdraw (4 s at the 500 ms cadence) keeps a dead room visible
        // without flooding logcat.
        const auto dbgWithdraw = [&](const char* stage) {
            static std::uint32_t s_withdrawLogs = 0;
            if ((s_withdrawLogs++ % 8u) == 0u) {
                SPZR_LOGW("room withdraw: {} casts={} exhausted={} level={}",
                          stage, budget.casts(),
                          budget.exhausted() ? 1 : 0,
                          adaptiveRayBudget_.level());
            }
        };

        // 1. Spherical environment probe, capped to reserve rays for other stages.
        RaycastSettings raySettings{};
        raySettings.rayCount = basic;
        out.base = measureEnvironment(budget, listener, raySettings);
        if (budget.exhausted()) { dbgWithdraw("env-exhausted"); return withdrawExhausted(); }
        if (!probeIsSane(out.base.probe)) {
            dbgWithdraw("env-unsane");
            return withdraw();
        }

        // 2. Directional probe, including any retry casts.
        DirectionalRoomSettings directionalSettings{};
        directionalSettings.rayCount = directional;
        out.directional = measureDirectionalRoom(budget, listener, directionalSettings);
        if (budget.exhausted()) { dbgWithdraw("dir-exhausted"); return withdrawExhausted(); }
        if (!out.directional.valid) {
            dbgWithdraw("dir-invalid");
            return withdraw();
        }
        out.base.probe.listenerUnderwater = out.directional.listenerUnderwater;

        // 3. SPP multi-bounce visibility (Modern Reverb only) with the shared
        // primary-ray allocation. Legacy (probe disabled) leaves snapshot.spp
        // empty, costs zero extra casts, and publishes the pre-SPP baseline.
        // Modern traces double the stage primary (up to 64 Fibonacci paths),
        // bounded by whatever is left of the 400-cast room budget after this
        // stage so the evaluator keeps its primary and the ceiling is never
        // crossed; the floor keeps today's behavior if headroom is short.
        if (sppProbeEnabled_) {
            const std::uint32_t headroom =
                budget.remaining() > primary ? budget.remaining() - primary : 0u;
            const unsigned sppRays =
                std::max(primary, std::min(primary * 2u, static_cast<unsigned>(headroom)));
            out.spp = measureSppRoom(budget, listener, out.base, &out.directional, sppRays);
            if (budget.exhausted()) { dbgWithdraw("spp-exhausted"); return withdrawExhausted(); }
        }

        // 4. SPR 4-band + echo evaluator with the same primary-ray allocation.
        // It remains the room authority; the SPP stage only modulates it below.
        SoundPhysicsConfig evalConfig = config_;
        evalConfig.environmentEvaluationRayCount = primary;
        // This is a room probe, not the independent per-source occlusion path.
        evalConfig.maxOcclusionRays = 1;
        evalConfig.environmentEvaluationRayBounces = 2;
        evalConfig.evaluateAmbientSounds = true;
        const Vec3 probeSource = listener + out.directional.clearProbeOffset;
        SoundInput input{};
        input.source = probeSource;
        input.listener = listener;
        input.ambient = true;
        input.sourceMaxDistance = 64.0f;
        AcousticResult eval = AcousticEvaluator::evaluate(budget, evalConfig, input);
        if (budget.exhausted()) { dbgWithdraw("eval-exhausted"); return withdrawExhausted(); }
        sanitizeResult(eval, listener);

        const auto& dir = out.directional;
        const float surfaceHardness = std::clamp(1.0f - dir.meanAbsorption, 0.08f, 0.98f);

        // Modern Reverb: SPP early/late return visibility modulates perceived
        // clarity smoothly around unity without replacing the base SPR band
        // distribution. Legacy (probe off or invalid measurement) keeps
        // sppGainMod == 1.0, i.e. exactly the pre-SPP send path.
        const auto& spp = out.spp;
        const bool sppBlend = sppProbeEnabled_ && spp.valid;
        const float sppVis =
            std::clamp(0.65f * spp.earlyVisibility + 0.35f * spp.lateVisibility, 0.0f, 1.0f);
        const float sppGainMod = (sppBlend && spp.hits > 0) ? (0.85f + 0.22f * sppVis) : 1.0f;

        // A measurement that casts rays and hits nothing is either genuinely open sky or
        // a block snapshot that has not been populated yet. Both produce identical
        // geometry, and until this was distinguished the second case published an
        // "infinite void" for the first seconds of a session - measurable in the 0.1.9.9
        // device log as `kind=open_void ... enc=0.00 dist=48.0m wet=0.000 rays=171` on the
        // first frame where a player existed, then again 4.7 s later, before settling into
        // `large_cavern`. Empty results from the first couple of measurements are treated
        // as "world not ready" and hold whatever was already published; once a real room
        // has been seen, an empty measurement is a real room exit and is published.
        const bool geometryEmpty =
            dir.totalHits == 0 && out.base.raysHit == 0;
        if (geometryEmpty && emptyWorldStreak_ < kEmptyWorldStreakLimit) {
            out.totalRaysCast = budget.casts();
            adaptiveRayBudget_.observe(out.totalRaysCast);
            ++emptyWorldStreak_;
            out.valid = false;
            return out;
        }
        emptyWorldStreak_ = 0;

        // RT Audio (Beta): measure 4V/S by walking diffuse paths. A local "distance to the
        // first surface" reads a pit in a cave floor as a 3 m box; the mean chord length is
        // the quantity Sabine actually assumes, and it stays put when only a small pocket
        // is added. Sampling is spread over ticks: a burst when the listener moves or the
        // number of receivers changes, then a trickle to keep converging - so standing in
        // a pit keeps improving the estimate instead of freezing one noisy walk.
        if (useMeasuredRoomGeometry_) {
            const bool moved =
                !chordAnchorValid_ || (listener - chordAnchor_).length() >= kChordResetDistance;
            if (moved) {
                // Retain most of the history so the estimate stays continuous; the burst of
                // extra rays below then pulls it towards the new position within a second.
                chordPaths_.forget(0.6);
                chordAnchor_ = listener;
                chordAnchorValid_ = true;
                chordFastTicksLeft_ = kChordFastTicks;
            }
            const bool fast = moved || chordFastTicksLeft_ > 0;
            if (chordFastTicksLeft_ > 0) --chordFastTicksLeft_;
            accumulateChordPaths(budget, listener, chordPaths_,
                                 fast ? kChordFastRayCount : kChordIdleRayCount,
                                 fast ? kChordFastBounces : kChordIdleBounces,
                                 std::min(budget.remaining(), fast ? 24u : 8u));
        } else {
            chordPaths_.reset();
            chordAnchorValid_ = false;
        }

        // The original-Java bridge is not operational yet. Do not silently
        // enable the earlier C++ SPP approximation in its place.
        out.totalRaysCast = budget.casts();
        adaptiveRayBudget_.observe(out.totalRaysCast);

        // Cross-validate irregular underground cave enclosures against the spherical 3D
        // spherical probe. Requires verified structural walls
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
            // Doorway transition: standing just inside a small door, the
            // directional ray statistics see the opening as a listener-
            // relative leak (its solid angle from the jamb), so authority
            // collapses even though the room's diffuse field is already
            // established - a 3x2 door is under 1% of a 15x15 room's
            // surface, and the whole-sphere probe still reads the space as
            // enclosed. Lift authority only in that signature (structural
            // walls + roof from verified3dCave, probe enclosed, directional
            // aperture wide open), capped below what a fully-enclosed room's
            // directional analysis already reports, so deep-room behaviour
            // and every outdoor scene stay unchanged.
            const float doorwayAuth =
                0.72f * detail::smoothstep01(0.84f, 0.97f, out.base.probe.enclosure) *
                detail::smoothstep01(0.15f, 0.40f, dir.openApertureFraction);
            revAuth = std::max(revAuth, std::clamp(doorwayAuth, 0.0f, 0.72f));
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
        // Sky-open terrain stays dry. Without this, sub-threshold structure
        // leftovers (canopy/terrain entranceBlend, partial cavity terms) slipped
        // past the 0.03 authority floor and the wet floor below then voiced open
        // fields at wet 0.25-0.46 - reverb where there is no room. Roofed
        // structures that classify as OpenField (a tall open-plan house reads
        // ceilingCoverage 0.43) keep their authority through the >= 0.40 roof
        // evidence check, and verified caves reclassify to an enclosed kind
        // above, so only genuinely sky-open spaces are affected.
        if (effectiveKind == AcousticSpaceKind::OpenField &&
            dir.ceilingCoverage < 0.40f) {
            revAuth = 0.0f;
        }

        // Use only the original spherical and directional room estimates.
        float targetDecay = 0.0f;
        float targetDensity = 0.0f;
        float targetGainHF = 1.0f;
        float targetWet = 0.0f;
        std::array<float, 4> targetSend{0.0f, 0.0f, 0.0f, 0.0f};
        std::array<float, 4> targetCutoff = eval.sendCutoff;

        if (revAuth > 0.0f) {
            const float baseDecay = sabineDecaySeconds(out.base.probe);
            const float dirDecay = dir.sabineDecaySeconds;
            // RT Audio (Beta): Sabine from the measured mean free path, V/S = mfp/4, so the
            // geometry guesswork drops out and the only inputs left are the measured path
            // length and the measured absorption. This is what stops a pit in a cave floor
            // being voiced as a small room - every other estimator is local, this one
            // averages the whole reachable volume.
            //
            // It REPLACES the blend below rather than joining it: averaging a correct number
            // with two local ones just makes it local again, which is the bug being fixed.
            bool chordDecayAvailable = false;
            float chordDecay = 0.0f;
            if (useMeasuredRoomGeometry_) {
                const float measuredMfp = chordPaths_.meanFreePath();
                // The directional tunnel estimator already reduces effectiveAlpha to
                // add heuristic axial growth. A measured chord is a diffuse estimate;
                // applying that reduction again exaggerates RT Audio tunnel decay.
                // Use the unboosted material and aperture loss for this calculation.
                const float alpha = effectiveKind == AcousticSpaceKind::Tunnel
                    ? std::clamp(dir.meanAbsorption * (1.0f - dir.openApertureFraction) +
                                     dir.openApertureFraction, 0.02f, 0.98f)
                    : std::clamp(dir.effectiveAbsorption, 0.02f, 0.98f);
                if (measuredMfp > 0.5f) {
                    // T60 = 0.161 * (V/S) / alpha, with V/S = mfp / 4.
                    const float candidate = 0.161f * (measuredMfp * 0.25f) / alpha;
                    if (std::isfinite(candidate) && candidate > 0.02f) {
                        chordDecay = std::clamp(candidate, 0.0f, kMaxReverbDecaySeconds);
                        chordDecayAvailable = true;
                        lastChordDecay_ = chordDecay;
                    }
                }
                // No walk yet (first tick after enabling): hold the last chord decay rather
                // than handing the decision back to the local estimators this toggle exists
                // to work around.
                if (!chordDecayAvailable && lastChordDecay_ > 0.02f) {
                    chordDecay = lastChordDecay_;
                    chordDecayAvailable = true;
                }
            }

            const float chordSpan = (chordDecayAvailable && chordDecay > 0.02f)
                ? std::clamp(2.0f * chordDecay, 0.0f, kMaxReverbDecaySeconds)
                : 0.0f;
            // Massive caverns scale on the long-range directional Sabine (96 m
            // walls + 128 m roof) up to the 30.0 s archetype cap, but only when
            // the directional estimate reaches the colossal floor (24 s) and
            // genuinely outruns the RT Audio chord walk: a 176 m dome reads
            // dir=30 s (walk unavailable or ~20.5 s), whereas a 40x20x40 cave
            // reads dir=17.9 s against its analytic walk 14.8 s and must stay
            // on the measured value (within 20% of analytic Sabine).
            // The probe's enclosure must NOT switch this formula - the old 48 m
            // range under-read every cavern beyond it, and raising the range to
            // 96 m let the probe see the far walls, which flipped the dome off
            // the directional path onto the num/den local blend (30 s -> 20.5 s).
            // SPP decay never feeds this blend (Legacy must not inherit the SPP
            // probe's single-sided radius estimate).
            if (effectiveKind == AcousticSpaceKind::LargeCavern && dirDecay >= 24.0f &&
                dirDecay > chordDecay) {
                if (chordSpan > 0.02f) {
                    targetDecay = 0.72f * dirDecay + 0.28f * std::max(chordSpan, dirDecay);
                } else {
                    targetDecay = std::max(dirDecay, baseDecay);
                }
            } else if (chordDecayAvailable) {
                targetDecay = chordDecay;
                // An open-sided Shelter/ Canyon has no enclosing surfaces to sustain a tail,
                // and EFX is modal density - the decay is an artifact there, not a
                // measurement. Full enclosures keep the measured value untouched.
                if (effectiveKind == AcousticSpaceKind::Shelter) {
                    targetDecay = std::min(targetDecay, 1.0f);
                } else if (effectiveKind == AcousticSpaceKind::Canyon) {
                    targetDecay = std::min(targetDecay, 2.5f);
                }
            } else {
                float num = 0.0f, den = 0.0f;
                // Long narrow tunnels are dominated by axial returns; the local
                // spherical and sparse bounce estimates mostly see nearby walls.
                // Give the measured directional span more weight only for tunnels.
                const bool tunnel = effectiveKind == AcousticSpaceKind::Tunnel;
                const float baseWeight = tunnel ? 0.20f : 0.30f;
                const float dirWeight = tunnel ? 0.65f : 0.50f;
                if (baseDecay > 0.02f) { num += baseWeight * baseDecay; den += baseWeight; }
                if (dirDecay > 0.02f)  { num += dirWeight * dirDecay;  den += dirWeight; }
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
            // Modern Reverb: blend in the SPP probe's mean visible return distance
            // so modal density follows what the listener can actually hear.
            if (sppBlend && spp.meanVisibleDistance > 0.5f) {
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
                const float acousticLength = dir.corridorLengthFullyResolved
                    ? dir.corridorLength
                    : std::max(dir.confirmedCorridorSpan,
                               std::max(12.0f, dir.minLateralSpan * 4.0f));
                const float axialBody =
                    std::clamp(0.45f * acousticLength, crossSection, 55.0f);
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

            // Start from original SPR 4-band gains, modulated by directional &
            // (Modern Reverb only) SPP visibility geometry.
            const float reverbScale = std::clamp(config_.reverbGain, 0.0f, 2.0f);
            for (std::size_t b = 0; b < 4; ++b) {
                const float g = std::clamp(
                    eval.sendGain[b] * revAuth * sppGainMod, 0.0f, 1.0f);
                targetSend[b] = g;
                targetCutoff[b] = std::clamp(
                    0.55f * eval.sendCutoff[b] + 0.45f * targetGainHF, 0.15f, 1.0f);
            }

            // Cavern darkening now lives in DECAY_HFRATIO, not here.
            //
            // This block used to multiply the send cutoff down for large caverns. That is
            // a lowpass applied BEFORE the reverb, so the tail was uniformly dark from the
            // first millisecond: no bright attack, no settling. Measured against the real
            // mechanism it was also self-defeating - with the send cutoff at 0.03 the
            // DECAY_HFRATIO lever only produced 0.8 dB of separation instead of 6.1 dB,
            // because there was no high-frequency energy left to decay at a different rate.
            //
            // The physical control (OpenAlSoftEfx::applyReverbShape now drives
            // AL_EAXREVERB_DECAY_HFRATIO from decay depth) gives the behaviour that was
            // actually being asked for: an ordinary, present attack whose tail warms down
            // into the low end as it rings out. Houses and tunnels keep a nearly flat HF
            // decay because the ratio scales with decay depth.
            //
            // Kept byte-identical on purpose: no cavern-specific cutoff change at all.

            // Additive geometric floor across bands so:
            //   * huge caverns (> 48 m) drive long reverb bands 2 & 3 smoothly,
            //   * enclosed rooms and medium caves produce warm, natural spatial tail,
            //   * cave mouths / irregular alcoves keep smooth proportional multi-band
            //     continuity instead of collapsing to near-zero sends,
            //   * narrow tunnels keep crisp early/mid stone reflections,
            //   * shelters contribute only soft early bands 0 & 1 (zero booming band 3).
            const float baseEnergy =
                std::clamp(revAuth * (0.48f + 0.52f * surfaceHardness) * sppGainMod *
                               reverbScale,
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
    RayCounts rayCounts_{};
    AdaptiveRayBudget adaptiveRayBudget_{};
    bool useMeasuredRoomGeometry_ = false;
    // Modern Reverb: run the SPP multi-bounce room probe and blend its evidence.
    bool sppProbeEnabled_ = false;
    // RT Audio (Beta): diffuse chord walk that measures 4V/S, so a small pocket inside a
    // big cave is not read as a small room.
    ChordPathState chordPaths_{};
    Vec3 chordAnchor_{};
    bool chordAnchorValid_ = false;
    std::uint16_t chordFastTicksLeft_ = 0;
    float lastChordDecay_ = 0.0f;  // held across ticks that have no fresh walk
    static constexpr double kChordResetDistance = 3.0;
    static constexpr unsigned kChordFastRayCount = 32;
    static constexpr unsigned kChordFastBounces = 48;
    static constexpr unsigned kChordIdleRayCount = 4;
    static constexpr unsigned kChordIdleBounces = 48;
    static constexpr std::uint16_t kChordFastTicks = 6;  // ~3 s of convergence
    RoomAcousticSnapshot snapshot_{};
    bool hasState_ = false;
    bool hasTiming_ = false;
    // Number of consecutive measurements that arrived with zero geometry hits before
    // the first real room was ever seen. Distinguished from a genuinely open sky so a
    // not-yet-populated block snapshot cannot be published as an infinite void.
    std::uint8_t emptyWorldStreak_ = 0;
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
