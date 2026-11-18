#pragma once

// Zero-allocation, lock-free, fault-proof underwater acoustics DSP for the
// "Water Drowning Effect" toggle (OG Bedrock 1.26.52 edition).
//
// Acoustic model:
//   - Cascaded 2-pole Butterworth low-pass (Q = 0.7071, zero resonant peak) + soft
//     1-pole flooded-ear-canal rolloff (~18 dB/oct total), sweeping logarithmically
//     from transparent air bypass down to ~340 Hz at full head submersion so treble
//     and upper mids vanish smoothly into warm, heavy real-life underwater pressure.
//   - Smooth loudness attenuation to ~0.45 (-6.9 dB) at full submersion.
//   - Dense-water reverb & echo suppression: `wetScale = (1 - s)^3` reduces reverb and
//     echo to 0.000 underwater (liquid density ~998 kg/m^3, impedance mismatch ~3600:1)
//     while smoothly absorbing any pre-existing cave tail over ~85 ms on splash entry.
//
// Anti-bug & crash safety guarantees:
//   - Zero heap allocations, zero locks, zero system calls, bounded channel count (1..8).
//   - Poles strictly bounded inside the unit circle at every sample rate (8..192 kHz,
//     including Android Bedrock's native 24 kHz and 48 kHz mixers).
//   - Bit-exact dry passthrough (0.000000 diff) whenever submersion is 0.
//   - Instant de-clicked bypass on pause/settings/menu/UI events so menus never muffle.
//   - Built-in 450 ms monotonic heartbeat watchdog so audio self-heals to 100% clear
//     dry output even if game ticks ever pause, stall, teleport, respawn, or unload.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace sprbedrock::audio {

class UnderwaterDrowningDsp final {
public:
    static constexpr std::size_t kMaxChannels = 8;
    static constexpr std::uint64_t kHeartbeatTimeoutNs = 450'000'000ULL;
    static constexpr float kFullSubmergedCutoffHz = 340.0f;
    static constexpr float kFullSubmergedGain = 0.45f; // ~ -6.9 dB real-life underwater level
    static constexpr float kPi = 3.14159265358979323846f;

    // Evaluates whether a heartbeat-guarded underwater flag is actively authorized.
    static bool isSubmersionAuthorized(bool rawSubmerged, bool uiGated,
                                       std::uint64_t lastHeartbeatNs,
                                       std::uint64_t nowNs) noexcept {
        if (!rawSubmerged || uiGated) return false;
        if (lastHeartbeatNs == 0 || nowNs == 0) return false;
        if (nowNs < lastHeartbeatNs) return false;
        return (nowNs - lastHeartbeatNs) <= kHeartbeatTimeoutNs;
    }

    // Dense-water wet reverb/echo multiplier: exact 1.0 in air, exact 0.0 underwater.
    static float wetDensityScale(float submersion) noexcept {
        if (!std::isfinite(submersion) || submersion <= 1.0e-4f) return 1.0f;
        if (submersion >= 0.999f) return 0.0f;
        const float air = std::clamp(1.0f - submersion, 0.0f, 1.0f);
        return air * air * air;
    }

    void reset() noexcept {
        submersion_ = 0.0f;
        coeffSubmersion_ = -1.0f;
        lastRate_ = 0;
        b0_ = 1.0f;
        b1_ = 0.0f;
        b2_ = 0.0f;
        a1_ = 0.0f;
        a2_ = 0.0f;
        onePoleG_ = 1.0f;
        z1_.fill(0.0f);
        z2_.fill(0.0f);
        lp1_.fill(0.0f);
    }

    // Processes interleaved dry world audio in-place and returns the current smoothed
    // submersion depth in [0.0, 1.0]. Completely bit-exact when inactive.
    float processDry(float* samples, unsigned int frames, int channels, int sampleRate,
                     bool submergedTarget, bool fastClear) noexcept {
        if (samples == nullptr || frames == 0 || channels <= 0) {
            if (!submergedTarget) submersion_ = 0.0f;
            return submersion_;
        }
        // Fast path: completely dry on land / menu / toggle off -> zero sample edits.
        if (!submergedTarget && submersion_ <= 1.0e-5f) {
            if (submersion_ != 0.0f) reset();
            return 0.0f;
        }

        const int sr = std::clamp(sampleRate > 0 ? sampleRate : 48000, 8000, 192000);
        if (sr != lastRate_) {
            clearFilterStates();
            lastRate_ = sr;
            coeffSubmersion_ = -1.0f;
        }
        // Only filter supported layouts (mono through 7.1); fail open to dry otherwise.
        if (static_cast<std::size_t>(channels) > kMaxChannels) {
            reset();
            return 0.0f;
        }

        const float target = submergedTarget ? 1.0f : 0.0f;
        // Fast 10 ms de-click ramp when entering pause/UI or toggling the module off;
        // natural organic plunge (85 ms) and ear-drain emergence (110 ms) in gameplay.
        const float tau = fastClear ? 0.010f : (submergedTarget ? 0.085f : 0.110f);
        const float envStep =
            std::clamp(1.0f - std::exp(-1.0f / std::max(1.0f, static_cast<float>(sr) * tau)),
                       1.0e-5f, 1.0f);

        const std::size_t nCh = static_cast<std::size_t>(channels);
        if (coeffSubmersion_ < 0.0f) {
            updateCoefficients(sr, std::max(submersion_, 0.001f));
        }

        for (unsigned int f = 0; f < frames; ++f) {
            submersion_ += (target - submersion_) * envStep;
            if (!std::isfinite(submersion_)) {
                reset();
                return 0.0f;
            }
            if (!submergedTarget && submersion_ < 5.0e-4f) {
                // Reached full dry clarity: leave remaining samples 100% bit-exact.
                reset();
                return 0.0f;
            }
            const float s = std::clamp(submersion_, 0.0f, 1.0f);

            // Refresh filter poles smoothly every 16 frames while transitioning.
            if ((f & 15u) == 0u && std::abs(s - coeffSubmersion_) > 0.004f) {
                updateCoefficients(sr, s);
            }

            // Smooth raised-ease dry/muffled crossfade over the initial 15% of immersion
            // guarantees bit-exact convergence to dry at s = 0 with zero phase jump.
            const float wetMix =
                (s < 0.15f) ? (s / 0.15f) * (s / 0.15f) * (3.0f - 2.0f * (s / 0.15f)) : 1.0f;
            const float levelGain = 1.0f - s * (1.0f - kFullSubmergedGain);

            const std::size_t base = static_cast<std::size_t>(f) * nCh;
            for (std::size_t c = 0; c < nCh; ++c) {
                const float raw = samples[base + c];
                if (!std::isfinite(raw)) {
                    samples[base + c] = 0.0f;
                    z1_[c] = z2_[c] = lp1_[c] = 0.0f;
                    continue;
                }
                const float x = std::clamp(raw, -4.0f, 4.0f);

                // Transposed Direct Form II biquad (superior numerical stability under
                // time-varying cutoff sweeps across dive/surface transitions).
                float y = b0_ * x + z1_[c];
                float nz1 = b1_ * x - a1_ * y + z2_[c];
                float nz2 = b2_ * x - a2_ * y;
                // Gentle 3rd-pole ear-canal warmth rolloff.
                float y3 = lp1_[c] + onePoleG_ * (y - lp1_[c]);

                if (!std::isfinite(y3) || !std::isfinite(nz1) || !std::isfinite(nz2)) {
                    z1_[c] = z2_[c] = lp1_[c] = 0.0f;
                    samples[base + c] = x;
                    continue;
                }
                z1_[c] = flushDenormal(nz1);
                z2_[c] = flushDenormal(nz2);
                lp1_[c] = flushDenormal(y3);

                const float blended = x + (y3 - x) * wetMix;
                samples[base + c] = flushDenormal(blended * levelGain);
            }
        }

        return std::clamp(submersion_, 0.0f, 1.0f);
    }

    float submersion() const noexcept { return submersion_; }

private:
    static float flushDenormal(float v) noexcept {
        return (std::abs(v) >= 1.0e-20f) ? v : 0.0f;
    }

    void clearFilterStates() noexcept {
        z1_.fill(0.0f);
        z2_.fill(0.0f);
        lp1_.fill(0.0f);
    }

    void updateCoefficients(int sr, float s) noexcept {
        const float clampedS = std::clamp(s, 0.0f, 1.0f);
        coeffSubmersion_ = clampedS;

        const float fs = static_cast<float>(sr);
        // Safe upper cutoff stays strictly <= 0.42 * fs (e.g. 10.08 kHz @ 24 kHz,
        // 18.0 kHz @ 48 kHz) so bilinear poles never approach Nyquist instability.
        const float maxCutHz = std::clamp(0.42f * fs, 2400.0f, 18000.0f);
        const float minCutHz = std::clamp(kFullSubmergedCutoffHz, 180.0f, 0.25f * fs);
        const float ratio = minCutHz / maxCutHz;
        const float fc = std::clamp(maxCutHz * std::pow(ratio, clampedS), minCutHz, maxCutHz);

        // 2nd-order Butterworth LPF (Q = 1/sqrt(2), maximally flat passband, 0 dB peak).
        const float w0 = std::clamp(2.0f * kPi * fc / fs, 0.01f, 0.88f * kPi);
        const float cosW = std::cos(w0);
        const float sinW = std::sin(w0);
        const float alpha = sinW * 0.70710678118f;
        const float invA0 = 1.0f / (1.0f + alpha);
        const float halfOneMinusCos = 0.5f * (1.0f - cosW);

        b0_ = halfOneMinusCos * invA0;
        b1_ = (1.0f - cosW) * invA0;
        b2_ = b0_;
        a1_ = (-2.0f * cosW) * invA0;
        a2_ = (1.0f - alpha) * invA0;

        // Companion 1-pole soft rolloff (sweeps from maxCutHz down to ~620 Hz) adds the
        // characteristic warm submerged-ear occlusion without silencing low mids.
        const float fc1 = std::clamp(fc * 1.82f, 320.0f, maxCutHz);
        const float g = 1.0f - std::exp(-2.0f * kPi * fc1 / fs);
        onePoleG_ = std::clamp(g, 0.01f, 1.0f);
    }

    float submersion_ = 0.0f;
    float coeffSubmersion_ = -1.0f;
    int lastRate_ = 0;
    float b0_ = 1.0f;
    float b1_ = 0.0f;
    float b2_ = 0.0f;
    float a1_ = 0.0f;
    float a2_ = 0.0f;
    float onePoleG_ = 1.0f;
    std::array<float, kMaxChannels> z1_{};
    std::array<float, kMaxChannels> z2_{};
    std::array<float, kMaxChannels> lp1_{};
};

} // namespace sprbedrock::audio
