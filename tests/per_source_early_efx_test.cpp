// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Host loopback check for the actual per-source early-EFX renderer.
#include "audio/OpenAlSoftEfx.hpp"
#include "audio/PushSourceRenderer.hpp"
#include <AL/alext.h>
#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

static double render(float earlyGain, float roomGain) {
    using namespace sprbedrock;
    constexpr int rate = 24000, frames = 256, blocks = 30;
    using Render = void (*)(ALCdevice*, ALCvoid*, ALCsizei);
    audio::OpenAlSoftEfx fx;
    if (!fx.initializeLoopback(rate)) return -1;
    auto prev = fx.makeCurrent();
    ALuint masterSource = 0;
    alGenSources(1, &masterSource);
    if (!masterSource || !fx.configureLoopbackVoicing(spr::SoundPhysicsConfig{}) ||
        !fx.wireLoopbackSource(masterSource, 0.0f, 0.0f) || !audio::PushSourceRenderer::start(rate)) {
        fx.restoreCurrent(prev); fx.shutdown(); return -1;
    }
    auto fn = reinterpret_cast<Render>(alcGetProcAddress(fx.device(), "alcRenderSamplesSOFT"));
    spr::AcousticResult room{}; room.evaluated = true;
    room.sendGain = {roomGain,roomGain,roomGain,roomGain};
    room.rtEarlySendGain = earlyGain; room.rtEarlyDelaySeconds = 0.02f;
    audio::PushSourceRenderer::publishChannelAcoustics(7, room);
    std::array<float, frames> mono{}; mono[0] = 0.9f;
    std::vector<float> output(frames * 2);
    double energy = 0;
    for (int i=0;i<blocks;++i) {
        if (i == 0 && !audio::PushSourceRenderer::submit(7, mono.data(), frames, 1, 1.0f)) { energy = -1; break; }
        audio::PushSourceRenderer::pumpGated(output.data(), frames, true, true, false, 1.0f);
        if (!fn) { energy = -1; break; }
        fn(fx.device(), output.data(), frames);
        for (float x : output) energy += double(x) * x;
    }
    if (alGetError() != AL_NO_ERROR || alcGetError(fx.device()) != ALC_NO_ERROR) energy = -1;
    audio::PushSourceRenderer::stop();
    alDeleteSources(1, &masterSource);
    fx.restoreCurrent(prev); fx.shutdown();
    return energy;
}
int main() {
    const double baseline = render(0, 0.00002f);
    const double early = render(0.1f, 0.00002f);
    const double blocked = render(0.1f, 0);
    std::printf("per-source early EFX energy baseline=%g early=%g blocked=%g\n", baseline, early, blocked);
    return baseline >= 0 && early > baseline + 1e-9 && blocked >= 0 && blocked < 1e-10 ? 0 : 1;
}
