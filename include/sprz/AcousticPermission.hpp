#pragma once
#include <algorithm>
#include <cmath>
namespace sprz::audio {
// Worker-owned state. Engine stays initialized. Fresh measurements grant input;
// a bounded tail window grants output only. All times are monotonic seconds.
struct AcousticPermission {
    double lastAllowed = -1e30;
    float output = 0;
    float step(bool allowed, double now, float dt) noexcept {
        if (allowed) lastAllowed = now;
        const bool tail = now >= lastAllowed && now - lastAllowed < 3.0;
        const float target = allowed || tail ? 1.0f : 0.0f;
        const float amount = std::clamp(dt / (target > output ? .05f : .20f), 0.0f, 1.0f);
        output += (target - output) * amount;
        if (output < 1e-5f) output = 0;
        return output;
    }
};
}
