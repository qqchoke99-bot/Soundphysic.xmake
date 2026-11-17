#include "audio/OpenAlSoftEfx.hpp"

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>
#include <AL/efx.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {
using namespace sprbedrock;
using RenderSamplesFn = void (*)(ALCdevice*, ALCvoid*, ALCsizei);

bool renderTest(bool echo) {
    audio::OpenAlSoftEfx efx;
    if (!efx.initializeLoopback(48000)) {
        std::fprintf(stderr, "OpenAL Soft loopback EFX init failed\n");
        return false;
    }
    ALCcontext* previous = efx.makeCurrent();
    if (!previous && alcGetCurrentContext() != efx.context()) {
        efx.shutdown();
        return false;
    }

    spr::SoundPhysicsConfig config;
    config.reverbGain = 1.0f;
    const bool configured = efx.configureReverbBands(config);
    ALuint source = 0, buffer = 0;
    alGenSources(1, &source);
    alGenBuffers(1, &buffer);
    alSourcei(source, AL_SOURCE_RELATIVE, AL_TRUE);

    spr::AcousticResult environment;
    environment.effectiveSource = {0.0, 0.0, 0.0};
    environment.directGain = 0.0f; // measure only the EFX wet return
    environment.directCutoff = 1.0f;
    environment.airAbsorption = 0.0f;
    if (echo) {
        environment.echoEnergy = 0.02f;
        environment.echoWetDb = -24.0f;
        environment.echoSendGain = 0.14f;
        environment.echoDelay = 0.075f;
        environment.echoLrDelay = 0.055f;
        environment.echoDamping = 0.55f;
        environment.echoFeedback = 0.12f;
        environment.echoSpread = -0.25f;
    } else {
        environment.sendGain = {0.12f, 0.08f, 0.06f, 0.04f};
        environment.sendCutoff = {1.0f, 0.95f, 0.9f, 0.85f};
    }
    const bool applied = efx.applySource(source, environment);

    constexpr ALsizei inputFrames = 512;
    constexpr ALCsizei outputFrames = 48000;
    std::array<float, inputFrames * 2> impulse{};
    impulse[0] = 0.75f;
    impulse[1] = 0.75f;
    std::vector<float> output(static_cast<std::size_t>(outputFrames) * 2, 0.0f);
    alBufferData(buffer, AL_FORMAT_STEREO_FLOAT32, impulse.data(),
                 static_cast<ALsizei>(impulse.size() * sizeof(float)), 48000);
    alSourceQueueBuffers(source, 1, &buffer);
    alSourcePlay(source);
    auto render = reinterpret_cast<RenderSamplesFn>(
        alcGetProcAddress(efx.device(), "alcRenderSamplesSOFT"));
    if (render) render(efx.device(), output.data(), outputFrames);

    const std::size_t skip = echo ? 1024U : 1024U;
    double wetEnergy = 0.0;
    for (std::size_t i = skip * 2; i < output.size(); ++i)
        wetEnergy += static_cast<double>(output[i]) * output[i];
    const bool ok = configured && applied && render && source && buffer &&
                    alGetError() == AL_NO_ERROR && alcGetError(efx.device()) == ALC_NO_ERROR &&
                    std::isfinite(wetEnergy) && wetEnergy > 1.0e-8;

    if (source) { alSourceStop(source); alDeleteSources(1, &source); }
    if (buffer) alDeleteBuffers(1, &buffer);
    efx.restoreCurrent(previous);
    efx.shutdown();
    if (!ok) std::fprintf(stderr, "%s EFX return failed (energy=%g configured=%d applied=%d)\n",
                          echo ? "Echo" : "Reverb", wetEnergy, configured, applied);
    return ok;
}
}

int main() {
    return renderTest(false) && renderTest(true) ? 0 : 1;
}
