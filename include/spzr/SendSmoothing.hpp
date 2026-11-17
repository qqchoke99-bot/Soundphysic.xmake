#pragma once

#include <algorithm>
#include <cmath>

namespace spzr::audio {

// First-order send ramp. A slower falling time constant avoids a step change at a
// cave exit; the effect itself is never touched, so its accumulated tail can ring out.
inline float smoothSend(float current, float target, float deltaSeconds,
                        float riseSeconds = 0.08f,
                        float fallSeconds = 0.35f) noexcept {
    if (!std::isfinite(current)) current = 0.0f;
    if (!std::isfinite(target)) target = 0.0f;
    if (!std::isfinite(deltaSeconds) || deltaSeconds <= 0.0f) return current;
    current = std::clamp(current, 0.0f, 1.0f);
    target = std::clamp(target, 0.0f, 1.0f);
    const float tau = target < current ? fallSeconds : riseSeconds;
    if (!std::isfinite(tau) || tau <= 0.0f) return target;
    const float alpha = 1.0f - std::exp(-deltaSeconds / tau);
    return current + (target - current) * alpha;
}

} // namespace spzr::audio
