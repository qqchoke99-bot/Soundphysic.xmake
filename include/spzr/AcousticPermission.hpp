#pragma once

#include <algorithm>
#include <cmath>

namespace spzr::audio {

// Worker-owned permission envelope. The OpenAL EFX engine stays initialized and
// warm at all times, but remains completely silent until a fresh, finite world
// acoustic evaluation grants input permission. When permission is withdrawn, new
// effect input stops immediately, existing tails remain audible through a bounded
// 3.0 s window, and the wet output gain fades linearly to exact zero over 200 ms.
struct AcousticPermission {
    static constexpr double kTailSeconds = 3.0;
    static constexpr double kMaxTailSeconds = 30.0;
    static constexpr float kAttackSeconds = 0.05f;
    static constexpr float kFadeSeconds = 0.20f;

    double lastAllowed = -1.0e30;
    float output = 0.0f;
    bool inputAllowed = false;
    bool tailActive = false;

    void reset() noexcept {
        lastAllowed = -1.0e30;
        output = 0.0f;
        inputAllowed = false;
        tailActive = false;
    }

    float step(bool allowed, double now, float dt,
               double tailWindowSeconds = kTailSeconds) noexcept {
        if (!std::isfinite(now)) {
            inputAllowed = false;
            tailActive = false;
            output = 0.0f;
            return 0.0f;
        }
        const float safeDt = std::isfinite(dt) && dt > 0.0f ? dt : 0.0f;
        const double holdSec = std::isfinite(tailWindowSeconds)
            ? std::clamp(tailWindowSeconds, kTailSeconds, kMaxTailSeconds)
            : kTailSeconds;
        inputAllowed = allowed;
        if (allowed) lastAllowed = now;
        tailActive = !allowed && lastAllowed > -1.0e20 &&
                     now >= lastAllowed && (now - lastAllowed) < holdSec;
        const float target = (allowed || tailActive) ? 1.0f : 0.0f;
        if (target > output) {
            const float delta = kAttackSeconds > 0.0f ? safeDt / kAttackSeconds : 1.0f;
            output = std::min(target, output + std::clamp(delta, 0.0f, 1.0f));
        } else if (target < output) {
            const float delta = kFadeSeconds > 0.0f ? safeDt / kFadeSeconds : 1.0f;
            output = std::max(target, output - std::clamp(delta, 0.0f, 1.0f));
        }
        if (output < 1.0e-5f) output = 0.0f;
        return output;
    }
};

}  // namespace spzr::audio
