// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

#include "spr/AcousticEvaluator.hpp"

namespace sprbedrock::audio {

// Physical 3D acoustic Doppler kinematics and pitch-ratio evaluation.
// Header-only, allocation-free, lock-free, and safe against teleports, zero-dt
// steps, 20 Hz game-tick quantization over 60-120 Hz render frames, co-located
// player self-sounds (footsteps/eating/hand actions), and close pass-by zero-distance
// singularities.
namespace doppler {

inline constexpr double kSpeedOfSound = 343.0;       // m/s (dry air at 20 C)
inline constexpr double kDefaultScale = 1.75;        // calibrated SPR gameplay Doppler scale
inline constexpr float kMinPitchRatio = 0.65f;       // safe lower pitch bound
inline constexpr float kMaxPitchRatio = 1.50f;       // safe upper pitch bound
inline constexpr double kMaxListenerSpeed = 85.0;    // m/s (elytra dive / blue-ice boat / terminal fall)
inline constexpr double kMaxSourceSpeed = 100.0;     // m/s (arrows / tridents / fireworks / fireballs)

inline bool finiteVec(spr::Vec3 v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

inline double smoothstep(double edge0, double edge1, double x) noexcept {
    if (edge1 <= edge0) return x >= edge1 ? 1.0 : 0.0;
    const double t = std::clamp((x - edge0) / (edge1 - edge0), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

inline spr::Vec3 clampSpeed(spr::Vec3 v, double maxSpeed) noexcept {
    if (!finiteVec(v) || maxSpeed <= 0.0) return {};
    const double len2 = v.lengthSquared();
    if (len2 <= maxSpeed * maxSpeed) return v;
    const double scale = maxSpeed / std::sqrt(len2);
    return v * scale;
}

// Sliding-window + EMA velocity estimator that converts stepped 20 Hz Minecraft
// positions sampled at arbitrary frame rates into smooth, teleport-immune 3D velocity.
class VelocityTracker final {
public:
    void reset() noexcept {
        count_ = 0;
        head_ = 0;
        velocity_ = {};
        lastPos_ = {};
        lastTime_ = 0.0;
        initialized_ = false;
    }

    void resetTo(spr::Vec3 pos, double timeSec) noexcept {
        reset();
        if (!finiteVec(pos) || !std::isfinite(timeSec)) return;
        initialized_ = true;
        lastPos_ = pos;
        lastTime_ = timeSec;
        pushSample(pos, timeSec);
    }

    spr::Vec3 observe(spr::Vec3 pos, double timeSec,
                      double maxSpeed = kMaxListenerSpeed) noexcept {
        if (!finiteVec(pos) || !std::isfinite(timeSec)) return velocity_;
        if (!initialized_) {
            resetTo(pos, timeSec);
            return {};
        }

        const double dt = timeSec - lastTime_;
        // Non-monotonic timestamp: ignore without corrupting history.
        if (dt <= 1.0e-4) return velocity_;
        // Long stall / pause / world reload: re-anchor cleanly at zero velocity.
        if (dt > 0.55) {
            resetTo(pos, timeSec);
            return {};
        }

        const spr::Vec3 stepDelta = pos - lastPos_;
        const double stepDist = stepDelta.length();
        // Reject teleports, /tp, respawn snaps, and dimension transitions: allow up to
        // a 6.5 m single-tick physics step or 1.25x maxSpeed * dt, whichever is larger.
        const double maxStepDist = std::max(6.5, maxSpeed * 1.25 * dt);
        if (stepDist > maxStepDist) {
            resetTo(pos, timeSec);
            return {};
        }

        // Choose the most recent history sample spanning at least one 50 ms Minecraft
        // physics tick (falling back to oldest available sample during initial warmup).
        constexpr double kTargetWindowSec = 0.052;
        std::size_t bestIdx = oldestIndex();
        for (std::size_t age = 0; age < count_; ++age) {
            const std::size_t idx = (head_ + kHistory - 1u - age) % kHistory;
            const double span = timeSec - history_[idx].timeSec;
            if (span >= kTargetWindowSec) {
                bestIdx = idx;
                break;
            }
        }

        const double spanDt = timeSec - history_[bestIdx].timeSec;
        if (spanDt >= 0.010) {
            const spr::Vec3 rawVel =
                clampSpeed((pos - history_[bestIdx].pos) * (1.0 / spanDt), maxSpeed);
            constexpr double kSmoothTauSec = 0.060;
            const double alpha = std::clamp(1.0 - std::exp(-dt / kSmoothTauSec), 0.05, 1.0);
            velocity_ = velocity_ + (rawVel - velocity_) * alpha;
            velocity_ = clampSpeed(velocity_, maxSpeed);
            if (velocity_.lengthSquared() < 1.0e-4) velocity_ = {};
        }

        lastPos_ = pos;
        lastTime_ = timeSec;
        pushSample(pos, timeSec);
        return velocity_;
    }

    // Smoothly decays velocity toward zero when a source stops sending position
    // updates (e.g. an arrow embedding into a wall or a static world emitter).
    spr::Vec3 decayIfIdle(double nowSec) noexcept {
        if (!initialized_ || !std::isfinite(nowSec)) return {};
        const double idle = nowSec - lastTime_;
        if (idle <= 0.11) return velocity_;
        if (idle >= 0.65) {
            velocity_ = {};
            return {};
        }
        const double decay = std::exp(-(idle - 0.11) / 0.075);
        const spr::Vec3 scaled = velocity_ * decay;
        return (scaled.lengthSquared() < 1.0e-4) ? spr::Vec3{} : scaled;
    }

    spr::Vec3 velocity() const noexcept { return velocity_; }
    spr::Vec3 lastPosition() const noexcept { return lastPos_; }
    double lastTime() const noexcept { return lastTime_; }
    bool initialized() const noexcept { return initialized_; }

private:
    struct Sample {
        spr::Vec3 pos{};
        double timeSec = 0.0;
    };
    static constexpr std::size_t kHistory = 8;

    void pushSample(spr::Vec3 pos, double timeSec) noexcept {
        history_[head_] = {pos, timeSec};
        head_ = (head_ + 1u) % kHistory;
        if (count_ < kHistory) ++count_;
    }

    std::size_t oldestIndex() const noexcept {
        return (count_ < kHistory) ? 0u : head_;
    }

    std::array<Sample, kHistory> history_{};
    std::size_t count_ = 0;
    std::size_t head_ = 0;
    spr::Vec3 velocity_{};
    spr::Vec3 lastPos_{};
    double lastTime_ = 0.0;
    bool initialized_ = false;
};

// Computes the instantaneous acoustic Doppler frequency multiplier f'/f0:
//   f'/f0 = (c + k * v_{L,r}) / (c + k * v_{S,r})
// where r_hat points from listener to source, v_{L,r} = v_L . r_hat is positive
// when the listener approaches the source, and v_{S,r} = v_S . r_hat is positive
// when the source recedes from the listener. Thus:
//   - approaching source or listener -> ratio > 1.0 (higher pitch)
//   - receding source or listener    -> ratio < 1.0 (lower pitch)
//   - stationary or perpendicular    -> ratio == 1.0 (exact unity)
inline float computePitchRatio(spr::Vec3 listenerPos, spr::Vec3 listenerVel,
                               spr::Vec3 sourcePos, spr::Vec3 sourceVel,
                               double scale = kDefaultScale) noexcept {
    if (!finiteVec(listenerPos) || !finiteVec(listenerVel) ||
        !finiteVec(sourcePos) || !finiteVec(sourceVel) ||
        !std::isfinite(scale) || scale <= 0.0) {
        return 1.0f;
    }

    const spr::Vec3 lv = clampSpeed(listenerVel, kMaxListenerSpeed);
    const spr::Vec3 sv = clampSpeed(sourceVel, kMaxSourceSpeed);
    const spr::Vec3 r = sourcePos - listenerPos;
    const double d2 = r.lengthSquared();
    const double d = std::sqrt(d2);

    // Capsule self-sound guard: player footsteps (y - 1.62), eating, bow draw,
    // armor rustle, and hand interactions spawn inside a ~1.0 m horizontal / ~2.0 m
    // vertical capsule around the listener with low independent source speed and must
    // never pitch-warble while running, jumping, or falling. Fast projectiles (arrows,
    // tridents, fireworks) whizzing past the ear remain fully active down to ~0.4 m.
    const double srcSpeed = sv.length();
    double distWeight = 0.0;
    if (srcSpeed >= 8.0) {
        distWeight = smoothstep(0.35, 1.15, d);
    } else {
        const double capsuleDist =
            std::sqrt(r.x * r.x + r.z * r.z + (0.45 * r.y) * (0.45 * r.y));
        distWeight = smoothstep(1.10, 2.30, capsuleDist);
    }
    if (distWeight <= 1.0e-5) return 1.0f;

    // Softened unit vector along listener -> source avoids any discontinuity on
    // near-zero closest-approach flybys and transitions smoothly from +1 to -1.
    constexpr double kSofteningSq = 0.64; // (0.8 m)^2
    const double invLen = 1.0 / std::sqrt(d2 + kSofteningSq);
    const spr::Vec3 rHat = r * invLen;

    const double vListenerToward = lv.dot(rHat);
    const double vSourceAway = sv.dot(rHat);
    const double closingSpeed = vListenerToward - vSourceAway;

    // Deadzone below 0.75 m/s prevents micro-jitter / sneak warble while keeping
    // walking (4.3 m/s), sprinting (5.6 m/s), minecarts (8 m/s), elytra (33 m/s),
    // and arrows (50 m/s) completely natural and unmistakable.
    const double speedWeight = smoothstep(0.75, 1.75, std::abs(closingSpeed));
    const double w = distWeight * speedWeight;
    if (w <= 1.0e-5) return 1.0f;

    constexpr double kMaxScaledRadial = 0.34 * kSpeedOfSound;
    const double scaledListener =
        std::clamp(scale * w * vListenerToward, -kMaxScaledRadial, kMaxScaledRadial);
    const double scaledSource =
        std::clamp(scale * w * vSourceAway, -kMaxScaledRadial, kMaxScaledRadial);

    const double ratio = (kSpeedOfSound + scaledListener) / (kSpeedOfSound + scaledSource);
    if (!std::isfinite(ratio)) return 1.0f;
    return std::clamp(static_cast<float>(ratio), kMinPitchRatio, kMaxPitchRatio);
}

} // namespace doppler
} // namespace sprbedrock::audio
