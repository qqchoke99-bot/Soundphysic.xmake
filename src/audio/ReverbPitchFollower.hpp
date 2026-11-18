#pragma once

// Zero-allocation real-time downward pitch follower for OpenAL Soft EFX reverb/echo
// (OG Bedrock 1.26.52 edition).
//
// Why this exists:
//   Standard LTI FDN reverbs and delay-line echoes hold previously injected spectral
//   energy at its original launch frequency. When a game sound steps or glides down
//   in pitch (e.g. C4 = 261.63 Hz -> C3 = 130.81 Hz), the lingering reverb tank keeps
//   ringing at C4 so the continuation sounds like C4 -> C4 instead of following the
//   original sound down to C3.
//
// How it keeps the wet tail faithful to the original pitch:
//   1. A McLeod NSDF (Normalized Square Difference Function) fundamental tracker on an
//      anti-aliased decimated mono tap measures f0 in [65 Hz, 1050 Hz] alongside strict
//      harmonicity clarity so unpitched footsteps/blocks/noise are never shifted.
//   2. On a fresh tonal sound, `anchorHz_` locks to the launch pitch at ratio = 1.0
//      (exact zero-latency sample-for-sample bypass — steady notes stay bit-exact).
//   3. When the live sound drops below `anchorHz_` (e.g. C4 -> C3, ratio r = 0.50):
//        - Incoming wet feed is time-preservingly pre-shifted by `1 / r` so new C3
//          energy enters the FDN phase-aligned with `anchorHz_` (zero duration or echo
//          delay change, zero OpenAL queue starvation).
//        - Rendered wet output is post-shifted by `r` so BOTH the already-circulating
//          C4 tail and the newly injected C3 reverb emerge together at exact `r * C4 = C3`.
//   4. After note-off, `r` holds steady for the entire continuing reverb/echo decay
//      tail until the tail drops below the silence floor, then resets cleanly to 1.0.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace sprbedrock::audio {

class FourGrainPitchShifter final {
public:
    static constexpr std::size_t kChannels = 2;
    static constexpr std::size_t kRingFrames = 4096; // power of two (~85 ms @ 48 kHz)
    static constexpr std::size_t kRingMask = kRingFrames - 1u;
    static constexpr std::size_t kNumGrains = 4;
    static constexpr float kMinRatio = 0.50f; // -12 semitones (full octave down, e.g. C4 -> C3)
    static constexpr float kMaxRatio = 2.00f; // +12 semitones (reciprocal pre-shift)
    static constexpr float kTwoPi = 6.2831853071795864769f;

    void configure(int sampleRate) noexcept {
        const int sr = std::clamp(sampleRate > 0 ? sampleRate : 48000, 8000, 192000);
        sampleRate_ = sr;
        // ~28 ms grain spans >= 3.6 full cycles at C3 (130.81 Hz) and > 7 cycles at C4.
        const int gf = static_cast<int>(std::lround(static_cast<float>(sr) * 0.028f));
        grainFrames_ = static_cast<float>(std::clamp(gf, 224, 1536));
        invGrainFrames_ = 1.0f / grainFrames_;
        reset();
    }

    void reset() noexcept {
        std::memset(ring_, 0, sizeof(ring_));
        writeIndex_ = 0;
        smoothedRatio_ = 1.0f;
        activeMix_ = 0.0f;
        primedFrames_ = 0;
        for (std::size_t g = 0; g < kNumGrains; ++g) {
            phases_[g] = static_cast<float>(g) * (1.0f / static_cast<float>(kNumGrains));
            delays_[g] = kMinDelayFrames;
        }
    }

    // Processes interleaved stereo frames in-place (`samples` has `frames * 2` floats).
    // Strictly bypassed (bit-exact passthrough) while `targetRatio` sits near 1.0.
    void processStereo(float* samples, int frames, float targetRatio) noexcept {
        if (samples == nullptr || frames <= 0) return;
        const float safeTarget = std::isfinite(targetRatio)
            ? std::clamp(targetRatio, kMinRatio, kMaxRatio)
            : 1.0f;
        const bool wantActive = std::abs(safeTarget - 1.0f) > 0.0035f;

        const float sr = static_cast<float>(sampleRate_);
        const float ratioStep = 1.0f - std::exp(-1.0f / std::max(1.0f, sr * 0.012f));
        const float mixStep = 1.0f - std::exp(-1.0f / std::max(1.0f, sr * 0.010f));
        const float maxDelay = static_cast<float>(kRingFrames - 8u);

        for (int f = 0; f < frames; ++f) {
            const std::size_t base = static_cast<std::size_t>(f) * kChannels;
            const float inL = sanitize(samples[base]);
            const float inR = sanitize(samples[base + 1u]);

            // Always keep the circular history warm so engaging a pitch drop never reads
            // stale zeros or produces a startup transient.
            ring_[writeIndex_][0] = inL;
            ring_[writeIndex_][1] = inR;

            const float prevMix = activeMix_;
            const float mixGoal = wantActive ? 1.0f : 0.0f;
            activeMix_ = flushTiny(activeMix_ + (mixGoal - activeMix_) * mixStep);
            smoothedRatio_ += (safeTarget - smoothedRatio_) * ratioStep;
            if (!wantActive && activeMix_ <= 1.0e-4f) {
                activeMix_ = 0.0f;
                smoothedRatio_ = 1.0f;
                samples[base] = inL;
                samples[base + 1u] = inR;
                writeIndex_ = (writeIndex_ + 1u) & kRingMask;
                if (primedFrames_ < kRingFrames) ++primedFrames_;
                continue;
            }

            // Initialize grain delays cleanly on the exact sample shifting engages.
            if (prevMix <= 1.0e-4f && activeMix_ > 1.0e-4f) {
                for (std::size_t g = 0; g < kNumGrains; ++g) {
                    phases_[g] =
                        static_cast<float>(g) * (1.0f / static_cast<float>(kNumGrains));
                    delays_[g] = initialDelay(phases_[g], smoothedRatio_, maxDelay);
                }
            }

            const float availMax = std::clamp(
                static_cast<float>(primedFrames_ > 6u ? primedFrames_ - 4u : 4u),
                kMinDelayFrames, maxDelay);

            float wetL = 0.0f;
            float wetR = 0.0f;
            const float delayDelta = 1.0f - smoothedRatio_;
            for (std::size_t g = 0; g < kNumGrains; ++g) {
                float p = phases_[g];
                // Quarter-staggered Hann windows sum to exact unity (1.000000) everywhere.
                const float w = 0.25f * (1.0f - std::cos(kTwoPi * p));
                const float d = std::clamp(delays_[g], kMinDelayFrames, availMax);
                wetL += w * readCubic(d, 0);
                wetR += w * readCubic(d, 1);

                p += invGrainFrames_;
                if (p >= 1.0f) {
                    p -= 1.0f;
                    // Grain window value & slope are both zero at p = 0: click-free reset.
                    delays_[g] = initialDelay(p, smoothedRatio_, availMax);
                } else {
                    delays_[g] = std::clamp(delays_[g] + delayDelta, kMinDelayFrames, availMax);
                }
                phases_[g] = p;
            }

            // Constant-power compensation across 4 quarter-staggered Hann grains
            // (sum E[w_g^2] = 3/8 => sqrt(8/3) ~= 1.633 for uncorrelated shifted phases,
            // smoothly tapering to exact 1.0 coherent unity as ratio -> 1.0).
            const float decorrel =
                std::clamp(std::abs(smoothedRatio_ - 1.0f) / 0.06f, 0.0f, 1.0f);
            const float makeup = 1.0f + 0.58f * decorrel;
            wetL = sanitize(wetL * makeup);
            wetR = sanitize(wetR * makeup);

            const float m = std::clamp(activeMix_, 0.0f, 1.0f);
            samples[base] = flushTiny(inL + (wetL - inL) * m);
            samples[base + 1u] = flushTiny(inR + (wetR - inR) * m);

            writeIndex_ = (writeIndex_ + 1u) & kRingMask;
            if (primedFrames_ < kRingFrames) ++primedFrames_;
        }
    }

    float currentRatio() const noexcept { return smoothedRatio_; }
    float activeMix() const noexcept { return activeMix_; }

private:
    static constexpr float kMinDelayFrames = 4.0f;

    static float sanitize(float x) noexcept {
        if (!std::isfinite(x) || std::abs(x) < 1.0e-20f) return 0.0f;
        return std::clamp(x, -4.0f, 4.0f);
    }

    static float flushTiny(float x) noexcept {
        return (std::isfinite(x) && std::abs(x) >= 1.0e-20f) ? x : 0.0f;
    }

    float initialDelay(float phase, float ratio, float maxDelay) const noexcept {
        float d = kMinDelayFrames;
        if (ratio < 1.0f) {
            d += phase * (1.0f - ratio) * grainFrames_;
        } else if (ratio > 1.0f) {
            d += (1.0f - phase) * (ratio - 1.0f) * grainFrames_;
        }
        return std::clamp(d, kMinDelayFrames, maxDelay);
    }

    // 4-point Catmull-Rom cubic fractional interpolation.
    float readCubic(float delayFrames, std::size_t ch) const noexcept {
        const float readPos = static_cast<float>(writeIndex_) - delayFrames +
                              static_cast<float>(kRingFrames * 2u);
        const std::size_t idx = static_cast<std::size_t>(readPos);
        const float t = readPos - static_cast<float>(idx);
        const float y0 = ring_[(idx - 1u) & kRingMask][ch];
        const float y1 = ring_[idx & kRingMask][ch];
        const float y2 = ring_[(idx + 1u) & kRingMask][ch];
        const float y3 = ring_[(idx + 2u) & kRingMask][ch];
        const float c0 = y1;
        const float c1 = 0.5f * (y2 - y0);
        const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
        const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
        return ((c3 * t + c2) * t + c1) * t + c0;
    }

    int sampleRate_ = 48000;
    float grainFrames_ = 1344.0f;
    float invGrainFrames_ = 1.0f / 1344.0f;
    std::size_t writeIndex_ = 0;
    std::size_t primedFrames_ = 0;
    float smoothedRatio_ = 1.0f;
    float activeMix_ = 0.0f;
    std::array<float, kNumGrains> phases_{};
    std::array<float, kNumGrains> delays_{};
    float ring_[kRingFrames][kChannels]{};
};

struct PitchEstimate {
    bool valid = false;
    float freqHz = 0.0f;
    float clarity = 0.0f;
    float rms = 0.0f;
};

// Lightweight zero-allocation McLeod NSDF fundamental frequency estimator.
class NsdfPitchDetector final {
public:
    static constexpr std::size_t kWindow = 256;
    static constexpr std::size_t kWindowMask = kWindow - 1u;
    static constexpr std::size_t kHop = 64;
    static constexpr std::size_t kMaxLag = 112;
    static constexpr float kMinFreqHz = 62.0f;   // below C2 (65.41 Hz), covers C3 (130.81 Hz)
    static constexpr float kMaxFreqHz = 1060.0f; // above C6 (1046.50 Hz), covers C4 (261.63 Hz)
    static constexpr float kClarityThreshold = 0.68f;
    static constexpr float kKeyMaxRelThreshold = 0.86f;
    static constexpr float kMinRms = 0.0045f;

    void configure(int sampleRate) noexcept {
        const int sr = std::clamp(sampleRate > 0 ? sampleRate : 48000, 8000, 192000);
        decimFactor_ = std::clamp(static_cast<int>(std::lround(static_cast<float>(sr) / 6000.0f)),
                                  1, 32);
        decimRate_ = static_cast<float>(sr) / static_cast<float>(decimFactor_);
        minLag_ = std::clamp(static_cast<int>(std::floor(decimRate_ / kMaxFreqHz)),
                             4, static_cast<int>(kMaxLag) - 4);
        maxLag_ = std::clamp(static_cast<int>(std::ceil(decimRate_ / kMinFreqHz)),
                             minLag_ + 2, static_cast<int>(kMaxLag));

        // 2-pole Butterworth anti-aliasing filter well below decimated Nyquist.
        const float fc = std::min(1350.0f, 0.38f * decimRate_);
        const float w0 = 6.28318530718f * fc / static_cast<float>(sr);
        const float cosW = std::cos(w0);
        const float alpha = std::sin(w0) / 1.41421356237f;
        const float invA0 = 1.0f / (1.0f + alpha);
        b0_ = (0.5f * (1.0f - cosW)) * invA0;
        b1_ = (1.0f - cosW) * invA0;
        b2_ = b0_;
        a1_ = (-2.0f * cosW) * invA0;
        a2_ = (1.0f - alpha) * invA0;
        reset();
    }

    void reset() noexcept {
        std::memset(buf_, 0, sizeof(buf_));
        writePos_ = 0;
        filled_ = 0;
        decimPhase_ = 0;
        hopCount_ = 0;
        x1_ = x2_ = y1_ = y2_ = 0.0f;
        histCount_ = 0;
        histPos_ = 0;
        histHz_.fill(0.0f);
        last_ = PitchEstimate{};
    }

    // Feeds interleaved stereo samples and returns the freshest pitch estimate.
    PitchEstimate observeStereo(const float* stereo, int frames) noexcept {
        if (stereo == nullptr || frames <= 0) return last_;
        for (int f = 0; f < frames; ++f) {
            const float l = stereo[static_cast<std::size_t>(f) * 2u];
            const float r = stereo[static_cast<std::size_t>(f) * 2u + 1u];
            const float mono = (std::isfinite(l) && std::isfinite(r))
                ? std::clamp(0.5f * (l + r), -2.0f, 2.0f)
                : 0.0f;

            // Anti-aliasing low-pass before integer decimation.
            float y = b0_ * mono + b1_ * x1_ + b2_ * x2_ - a1_ * y1_ - a2_ * y2_;
            if (!std::isfinite(y) || std::abs(y) < 1.0e-20f) y = 0.0f;
            x2_ = x1_;
            x1_ = mono;
            y2_ = y1_;
            y1_ = y;

            if (++decimPhase_ >= decimFactor_) {
                decimPhase_ = 0;
                buf_[writePos_] = y;
                writePos_ = (writePos_ + 1u) & kWindowMask;
                if (filled_ < kWindow) ++filled_;
                if (++hopCount_ >= kHop && filled_ >= kWindow) {
                    hopCount_ = 0;
                    analyzeWindow();
                }
            }
        }
        return last_;
    }

    const PitchEstimate& last() const noexcept { return last_; }

private:
    void analyzeWindow() noexcept {
        float x[kWindow];
        double mean = 0.0;
        for (std::size_t i = 0; i < kWindow; ++i) {
            const float v = buf_[(writePos_ + i) & kWindowMask];
            x[i] = v;
            mean += static_cast<double>(v);
        }
        mean /= static_cast<double>(kWindow);

        double energy = 0.0;
        for (std::size_t i = 0; i < kWindow; ++i) {
            x[i] -= static_cast<float>(mean);
            energy += static_cast<double>(x[i]) * static_cast<double>(x[i]);
        }
        const float rms = static_cast<float>(std::sqrt(energy / static_cast<double>(kWindow)));
        if (rms < kMinRms) {
            histCount_ = 0;
            last_ = {false, 0.0f, 0.0f, rms};
            return;
        }

        float nsdf[kMaxLag + 1u]{};
        double m = 2.0 * energy;
        nsdf[0] = 1.0f;
        const int maxL = maxLag_;
        for (int tau = 1; tau <= maxL; ++tau) {
            const float dropEnd = x[kWindow - static_cast<std::size_t>(tau)];
            const float dropBeg = x[static_cast<std::size_t>(tau - 1)];
            m -= static_cast<double>(dropEnd) * static_cast<double>(dropEnd) +
                 static_cast<double>(dropBeg) * static_cast<double>(dropBeg);
            if (m <= 1.0e-12) {
                nsdf[tau] = 0.0f;
                continue;
            }
            const std::size_t len = kWindow - static_cast<std::size_t>(tau);
            double acf = 0.0;
            for (std::size_t j = 0; j < len; ++j) {
                acf += static_cast<double>(x[j]) *
                       static_cast<double>(x[j + static_cast<std::size_t>(tau)]);
            }
            nsdf[tau] = static_cast<float>(std::clamp((2.0 * acf) / m, -1.0, 1.0));
        }

        // McLeod key-maxima extraction after the initial positive lobe crosses zero.
        int tau = 1;
        while (tau <= maxL && nsdf[tau] > 0.0f) ++tau;
        if (tau < minLag_) {
            // Advance into our valid pitch range, ensuring we begin from a <= 0 trough
            // if already inside an above-range positive lobe.
            while (tau < minLag_ && tau <= maxL) ++tau;
        }

        struct Peak {
            int lag = 0;
            float val = -1.0f;
        };
        std::array<Peak, 24> peaks{};
        std::size_t peakCount = 0;
        float globalMax = 0.0f;

        bool inPos = false;
        Peak cur{};
        for (int t = std::max(tau, minLag_); t < maxL; ++t) {
            const float v = nsdf[t];
            if (v > 0.0f) {
                if (!inPos) {
                    inPos = true;
                    cur = {t, v};
                } else if (v > cur.val) {
                    cur = {t, v};
                }
            } else if (inPos) {
                inPos = false;
                if (cur.lag > minLag_ && cur.lag < maxL &&
                    nsdf[cur.lag] >= nsdf[cur.lag - 1] &&
                    nsdf[cur.lag] >= nsdf[cur.lag + 1]) {
                    if (peakCount < peaks.size()) peaks[peakCount++] = cur;
                    if (cur.val > globalMax) globalMax = cur.val;
                }
            }
        }
        if (inPos && cur.lag > minLag_ && cur.lag < maxL &&
            nsdf[cur.lag] >= nsdf[cur.lag - 1] &&
            nsdf[cur.lag] >= nsdf[cur.lag + 1]) {
            if (peakCount < peaks.size()) peaks[peakCount++] = cur;
            if (cur.val > globalMax) globalMax = cur.val;
        }

        if (peakCount == 0 || globalMax < kClarityThreshold) {
            histCount_ = 0;
            last_ = {false, 0.0f, globalMax, rms};
            return;
        }

        const float accept = kKeyMaxRelThreshold * globalMax;
        Peak chosen = peaks[0];
        for (std::size_t i = 0; i < peakCount; ++i) {
            if (peaks[i].val >= accept) {
                chosen = peaks[i];
                break;
            }
        }

        // Parabolic interpolation around the selected key maximum for sub-sample accuracy.
        const float yM = nsdf[chosen.lag - 1];
        const float y0 = nsdf[chosen.lag];
        const float yP = nsdf[chosen.lag + 1];
        const float denom = 2.0f * (yM - 2.0f * y0 + yP);
        const float delta = (std::abs(denom) > 1.0e-6f)
            ? std::clamp((yM - yP) / denom, -0.5f, 0.5f)
            : 0.0f;
        const float refinedLag = static_cast<float>(chosen.lag) + delta;
        const float rawHz = (refinedLag > 1.0f) ? (decimRate_ / refinedLag) : 0.0f;
        if (!std::isfinite(rawHz) || rawHz < kMinFreqHz || rawHz > kMaxFreqHz) {
            last_ = {false, 0.0f, chosen.val, rms};
            return;
        }

        // 3-point median filter eliminates isolated transient transition glitches while
        // adding <= 10 ms latency to genuine pitch drops.
        histHz_[histPos_] = rawHz;
        histPos_ = (histPos_ + 1u) % 3u;
        if (histCount_ < 3u) ++histCount_;
        float filteredHz = rawHz;
        if (histCount_ == 3u) {
            std::array<float, 3> sorted = histHz_;
            if (sorted[0] > sorted[1]) std::swap(sorted[0], sorted[1]);
            if (sorted[1] > sorted[2]) std::swap(sorted[1], sorted[2]);
            if (sorted[0] > sorted[1]) std::swap(sorted[0], sorted[1]);
            filteredHz = sorted[1];
        }
        last_ = {true, filteredHz, chosen.val, rms};
    }

    int decimFactor_ = 8;
    float decimRate_ = 6000.0f;
    int minLag_ = 5;
    int maxLag_ = 97;
    float b0_ = 1.0f, b1_ = 0.0f, b2_ = 0.0f, a1_ = 0.0f, a2_ = 0.0f;
    float x1_ = 0.0f, x2_ = 0.0f, y1_ = 0.0f, y2_ = 0.0f;
    std::size_t writePos_ = 0;
    std::size_t filled_ = 0;
    int decimPhase_ = 0;
    std::size_t hopCount_ = 0;
    std::size_t histCount_ = 0;
    std::size_t histPos_ = 0;
    std::array<float, 3> histHz_{};
    PitchEstimate last_{};
    float buf_[kWindow]{};
};

// Coordinates reciprocal input pre-shift (1/r) and wet output post-shift (r) around
// OpenAL Soft's EFX loopback renderer so downward-moving sounds (e.g. C4 -> C3) pull
// the entire active reverb & echo tail smoothly down to the original sound's pitch and
// sustain that true ending pitch throughout the remaining decay tail.
class ReverbPitchFollower final {
public:
    static constexpr float kMinDownRatio = 0.50f;  // full octave down (C4 -> C3)
    static constexpr float kEngageRatio = 0.977f;  // ~40 cents deadband keeps vibrato untouched

    void configure(int sampleRate) noexcept {
        sampleRate_ = std::clamp(sampleRate > 0 ? sampleRate : 48000, 8000, 192000);
        detector_.configure(sampleRate_);
        inShifter_.configure(sampleRate_);
        outShifter_.configure(sampleRate_);
        reset();
    }

    void reset() noexcept {
        detector_.reset();
        inShifter_.reset();
        outShifter_.reset();
        hasAnchor_ = false;
        anchorHz_ = 0.0f;
        targetRatio_ = 1.0f;
        appliedRatio_ = 1.0f;
        drySilentSec_ = 10.0f;
        tonalHoldSec_ = 0.0f;
        steadyLowHoldSec_ = 0.0f;
        lastDroppedHz_ = 0.0f;
        lastWetRms_ = 0.0f;
    }

    // Analyzes incoming dry stereo audio (when `inputAllowed` is true) and pre-shifts
    // the wet-feed copy in `wetFeedStereo` by `1 / appliedRatio_` so newly entering
    // lowered notes stay pitch-aligned with the post-shifted reverb tank.
    void prepareWetInput(float* wetFeedStereo, int frames, bool inputAllowed) noexcept {
        if (frames <= 0) return;
        const float dt = static_cast<float>(frames) / static_cast<float>(sampleRate_);

        if (!inputAllowed || wetFeedStereo == nullptr) {
            drySilentSec_ = std::min(drySilentSec_ + dt, 30.0f);
            tonalHoldSec_ = 0.0f;
            // Hold `targetRatio_` steady while the continuing reverb tail decays out so
            // a C4 -> C3 sound keeps ringing at C3 all the way down to silence.
            if (lastWetRms_ < 0.0008f && drySilentSec_ > 0.25f) {
                hasAnchor_ = false;
                anchorHz_ = 0.0f;
                targetRatio_ = 1.0f;
                detector_.reset();
            }
            stepRatio(dt);
            return;
        }

        // Measure broadband input RMS alongside NSDF tonal pitch.
        const std::size_t count = static_cast<std::size_t>(frames) * 2u;
        double sq = 0.0;
        for (std::size_t i = 0; i < count; ++i) {
            const float s = std::isfinite(wetFeedStereo[i]) ? wetFeedStereo[i] : 0.0f;
            sq += static_cast<double>(s) * static_cast<double>(s);
        }
        const float dryRms =
            count > 0 ? static_cast<float>(std::sqrt(sq / static_cast<double>(count))) : 0.0f;

        const PitchEstimate est = detector_.observeStereo(wetFeedStereo, frames);
        const bool audible = dryRms >= 0.0040f;

        if (!audible) {
            drySilentSec_ = std::min(drySilentSec_ + dt, 30.0f);
            tonalHoldSec_ = 0.0f;
            if (lastWetRms_ < 0.0008f && drySilentSec_ > 0.25f) {
                hasAnchor_ = false;
                anchorHz_ = 0.0f;
                targetRatio_ = 1.0f;
                detector_.reset();
            }
        } else if (est.valid && est.freqHz > 0.0f) {
            const bool tailNegligible = lastWetRms_ < 0.0018f;
            const bool freshSeparatedPhrase =
                drySilentSec_ > 0.45f && dryRms > lastWetRms_ * 3.5f;

            if (!hasAnchor_ || tailNegligible || freshSeparatedPhrase) {
                hasAnchor_ = true;
                anchorHz_ = est.freqHz;
                targetRatio_ = 1.0f;
                tonalHoldSec_ = dt;
                steadyLowHoldSec_ = 0.0f;
                lastDroppedHz_ = 0.0f;
            } else {
                tonalHoldSec_ = std::min(tonalHoldSec_ + dt, 10.0f);
                const float rawRatio = est.freqHz / std::max(anchorHz_, 1.0f);
                if (rawRatio > 1.015f && rawRatio < 2.2f) {
                    // Sound climbed above the initial anchor (e.g. G3 -> C4 before
                    // dropping C4 -> C3): keep wet pitch at unity (never shift above
                    // OG pitch) while advancing the anchor to follow the upper note.
                    const float upAlpha = std::clamp(1.0f - std::exp(-dt / 0.055f), 0.0f, 1.0f);
                    anchorHz_ += (est.freqHz - anchorHz_) * upAlpha;
                    targetRatio_ = 1.0f;
                } else if (rawRatio <= kEngageRatio) {
                    // Downward pitch motion (e.g. C4 -> C3 => rawRatio = 0.50): pull the
                    // wet effect pitch down in unison with the original dry sound.
                    if (lastDroppedHz_ > 0.0f &&
                        std::abs(est.freqHz - lastDroppedHz_) <= lastDroppedHz_ * 0.025f) {
                        steadyLowHoldSec_ = std::min(steadyLowHoldSec_ + dt, 10.0f);
                    } else {
                        steadyLowHoldSec_ = 0.0f;
                    }
                    lastDroppedHz_ = est.freqHz;

                    if (steadyLowHoldSec_ > 0.90f) {
                        // Continuous long music/drone sustaining a new steady note for
                        // > 0.9 s: the prior high note was already pulled down into the
                        // new pitch, so gently re-center the anchor onto the sustained
                        // note so multi-minute music discs run at transparent unity.
                        const float settle =
                            std::clamp(1.0f - std::exp(-dt / 0.18f), 0.0f, 1.0f);
                        anchorHz_ += (est.freqHz - anchorHz_) * settle;
                    }
                    const float updatedRatio = est.freqHz / std::max(anchorHz_, 1.0f);
                    targetRatio_ = (updatedRatio <= kEngageRatio)
                        ? std::clamp(updatedRatio, kMinDownRatio, 1.0f)
                        : 1.0f;
                } else {
                    // Within +/-40 cents of anchor: stay at exact 1.0 unity pitch.
                    steadyLowHoldSec_ = 0.0f;
                    lastDroppedHz_ = 0.0f;
                    targetRatio_ = 1.0f;
                }
            }
            drySilentSec_ = 0.0f;
        } else {
            // Audible unpitched sound (footsteps, block breaks, broadband impacts).
            tonalHoldSec_ = 0.0f;
            if (hasAnchor_ && targetRatio_ < 0.995f && drySilentSec_ > 0.22f &&
                dryRms > lastWetRms_ * 2.2f) {
                // A distinct new unpitched world sound started after the prior tonal
                // phrase paused: relax gently back to unity so footsteps stay untouched.
                const float relax = std::clamp(1.0f - std::exp(-dt / 0.16f), 0.0f, 1.0f);
                targetRatio_ += (1.0f - targetRatio_) * relax;
                if (targetRatio_ > 0.992f) {
                    targetRatio_ = 1.0f;
                    hasAnchor_ = false;
                    anchorHz_ = 0.0f;
                }
            }
            drySilentSec_ = 0.0f;
        }

        stepRatio(dt);

        // Reciprocal pre-shift keeps new lower-pitched input at `anchorHz_` inside the
        // FDN/echo so post-shifting the mixed wet output by `appliedRatio_` lands BOTH
        // old and new reflections on the exact original pitch `est.freqHz`.
        const float preShift =
            (appliedRatio_ < 0.9965f)
                ? std::clamp(1.0f / appliedRatio_, 1.0f, FourGrainPitchShifter::kMaxRatio)
                : 1.0f;
        inShifter_.processStereo(wetFeedStereo, frames, preShift);
    }

    // Post-shifts rendered OpenAL wet output (`renderedStereo`, `frames * 2` floats)
    // by `appliedRatio_` (`<= 1.0`) and updates the active-tail energy tracker.
    void processWetOutput(float* renderedStereo, int frames, float wetRms) noexcept {
        lastWetRms_ = (std::isfinite(wetRms) && wetRms >= 0.0f) ? wetRms : 0.0f;
        if (renderedStereo == nullptr || frames <= 0) return;
        outShifter_.processStereo(renderedStereo, frames, appliedRatio_);
    }

    float appliedRatio() const noexcept { return appliedRatio_; }
    float preShiftRatio() const noexcept {
        return (appliedRatio_ < 0.9965f)
            ? std::clamp(1.0f / appliedRatio_, 1.0f, FourGrainPitchShifter::kMaxRatio)
            : 1.0f;
    }
    float targetRatio() const noexcept { return targetRatio_; }
    float anchorHz() const noexcept { return anchorHz_; }
    PitchEstimate lastEstimate() const noexcept { return detector_.last(); }

private:
    void stepRatio(float dt) noexcept {
        const float safeDt = std::isfinite(dt) ? std::clamp(dt, 0.0f, 0.25f) : 0.01f;
        // Track pitch drops promptly (~24 ms) so C4 -> C3 never leaves a lingering C4
        // overhang; glide back up gently (~55 ms) when a melody ascends.
        const float tau = (targetRatio_ < appliedRatio_) ? 0.024f : 0.055f;
        const float alpha = std::clamp(1.0f - std::exp(-safeDt / tau), 0.0f, 1.0f);
        appliedRatio_ = std::clamp(
            appliedRatio_ + (targetRatio_ - appliedRatio_) * alpha, kMinDownRatio, 1.0f);
        if (!std::isfinite(appliedRatio_)) appliedRatio_ = 1.0f;
        if (targetRatio_ >= 0.999f && appliedRatio_ > 0.9985f) {
            appliedRatio_ = 1.0f;
        }
    }

    int sampleRate_ = 48000;
    NsdfPitchDetector detector_{};
    FourGrainPitchShifter inShifter_{};
    FourGrainPitchShifter outShifter_{};
    bool hasAnchor_ = false;
    float anchorHz_ = 0.0f;
    float targetRatio_ = 1.0f;
    float appliedRatio_ = 1.0f;
    float drySilentSec_ = 10.0f;
    float tonalHoldSec_ = 0.0f;
    float steadyLowHoldSec_ = 0.0f;
    float lastDroppedHz_ = 0.0f;
    float lastWetRms_ = 0.0f;
};

} // namespace sprbedrock::audio
