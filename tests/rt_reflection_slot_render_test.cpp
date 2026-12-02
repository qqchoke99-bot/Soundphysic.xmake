// Regression: changing the EFX effect object is not enough; the live slot must
// receive its updated properties. Compare wet impulse energy before 80 ms with
// 0 ms versus 100 ms reflection delay. No source dry signal or late tail is routed.
#include "audio/OpenAlSoftEfx.hpp"
#include <AL/alext.h>
#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {
double renderEarlyEnergy(float distance) {
    using Render = void (*)(ALCdevice*, ALCvoid*, ALCsizei);
    constexpr int rate = 24000;
    constexpr int frames = rate * 80 / 1000;
    sprbedrock::audio::OpenAlSoftEfx fx;
    if (!fx.initializeLoopback(rate)) return -1.0;
    ALCcontext* previous = fx.makeCurrent();
    bool ok = fx.configureLoopbackVoicing(sprbedrock::spr::SoundPhysicsConfig{});
    auto render = reinterpret_cast<Render>(alcGetProcAddress(fx.device(), "alcRenderSamplesSOFT"));
    const ALuint effect = fx.reverbs()[0];
    const ALuint slot = fx.slots()[0];
    ok = ok && render && effect && slot;
    // Suppress the late component so only the early cluster contributes.
    alEffectf(effect, AL_EAXREVERB_LATE_REVERB_GAIN, 0.0f);
    alAuxiliaryEffectSloti(slot, AL_EFFECTSLOT_EFFECT, static_cast<ALint>(effect));
    ok = fx.applyReflectionShape(true, 1.0f, distance) && ok;

    ALuint source = 0, buffer = 0, mute = 0;
    alGenSources(1, &source);
    alGenBuffers(1, &buffer);
    alGenFilters(1, &mute);
    alFilteri(mute, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
    alFilterf(mute, AL_LOWPASS_GAIN, 0.0f);
    alSourcei(source, AL_DIRECT_FILTER, static_cast<ALint>(mute));
    alSourcei(source, AL_SOURCE_RELATIVE, AL_TRUE);
    alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slot), 0, AL_FILTER_NULL);
    std::array<float, 512 * 2> impulse{};
    impulse[0] = impulse[1] = 0.8f;
    alBufferData(buffer, AL_FORMAT_STEREO_FLOAT32, impulse.data(),
                 static_cast<ALsizei>(sizeof(impulse)), rate);
    alSourcei(source, AL_BUFFER, static_cast<ALint>(buffer));
    alSourcePlay(source);
    std::vector<float> samples(frames * 2, 0.0f);
    if (render) render(fx.device(), samples.data(), frames);
    double energy = 0.0;
    for (float sample : samples) energy += static_cast<double>(sample) * sample;
    ok = ok && alGetError() == AL_NO_ERROR && alcGetError(fx.device()) == ALC_NO_ERROR;
    alSourceStop(source);
    if (source) alDeleteSources(1, &source);
    if (buffer) alDeleteBuffers(1, &buffer);
    if (mute) alDeleteFilters(1, &mute);
    fx.restoreCurrent(previous);
    fx.shutdown();
    return ok && std::isfinite(energy) ? energy : -1.0;
}
} // namespace

int main() {
    const double immediate = renderEarlyEnergy(0.0f);
    const double delayed = renderEarlyEnergy(34.3f);
    std::printf("RT reflection slot early energy: immediate=%g delayed=%g\n", immediate, delayed);
    if (immediate <= 1.0e-10 || delayed < 0.0 || delayed >= immediate * 0.1) {
        std::fprintf(stderr, "Reflection delay did not reach the live EFX slot\n");
        return 1;
    }
    return 0;
}
