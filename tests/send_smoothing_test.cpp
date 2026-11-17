#include <cmath>
#include <cstdio>
#include "sprz/SendSmoothing.hpp"

int main() {
    using sprz::audio::smoothSend;
    int failures = 0;
    const auto expect = [&](bool ok, const char* message) {
        if (!ok) { std::fprintf(stderr, "[send-smoothing] FAILED: %s\n", message); ++failures; }
    };

    const float firstFall = smoothSend(1.0f, 0.0f, 0.01f);
    expect(firstFall < 1.0f && firstFall > 0.9f,
           "a cave exit must ramp down rather than step to zero");
    float falling = 1.0f;
    for (int i = 0; i < 100; ++i) falling = smoothSend(falling, 0.0f, 0.01f);
    expect(falling < 0.06f, "an open-area send must converge to dry");

    const float firstRise = smoothSend(0.0f, 1.0f, 0.01f);
    expect(firstRise > (1.0f - firstFall) && firstRise > 0.0f,
           "a measured reverb send must rise smoothly from silence");
    expect(std::abs(smoothSend(0.4f, 0.0f, 0.0f) - 0.4f) < 1e-6f,
           "zero elapsed time must not change a send");

    if (failures == 0) std::printf("[send-smoothing] cave-exit send ramp behaves\n");
    return failures == 0 ? 0 : 1;
}
