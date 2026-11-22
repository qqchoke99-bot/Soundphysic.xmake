#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>
#include <AL/efx.h>

#include "audio/OpenAlSoftEfx.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <vector>

namespace {
using OpenLoopbackFn = ALCdevice* (*)(const ALCchar*);
using FormatSupportedFn = ALCboolean (*)(ALCdevice*, ALCsizei, ALCenum, ALCenum);
using RenderSamplesFn = void (*)(ALCdevice*, ALCvoid*, ALCsizei);

bool verifyRequestedHrtfContext() {
    sprbedrock::audio::OpenAlSoftEfx efx;
    if (!efx.initializeLoopback(48000, /*requestHrtf=*/true)) {
        std::fprintf(stderr, "OpenAL Soft loopback rejected HRTF context initialization\n");
        return false;
    }
    const bool extension = alcIsExtensionPresent(efx.device(), "ALC_SOFT_HRTF") == ALC_TRUE;
    const bool enabled = efx.hrtfEnabled();
    const bool noError = alcGetError(efx.device()) == ALC_NO_ERROR;
    bool directional = !enabled;
    if (enabled) {
        ALCcontext* previous = efx.makeCurrent();
        auto render = reinterpret_cast<RenderSamplesFn>(
            alcGetProcAddress(efx.device(), "alcRenderSamplesSOFT"));
        ALuint source = 0, buffer = 0;
        alGenSources(1, &source);
        alGenBuffers(1, &buffer);
        std::array<short, 128> impulse{};
        impulse[0] = 16000;
        alBufferData(buffer, AL_FORMAT_MONO16, impulse.data(),
                     static_cast<ALsizei>(impulse.size() * sizeof(short)), 48000);
        alSourcei(source, AL_BUFFER, static_cast<ALint>(buffer));
        alSourcei(source, AL_SOURCE_RELATIVE, AL_TRUE);
        alSourcef(source, AL_ROLLOFF_FACTOR, 0.0f);
        alSourcef(source, AL_REFERENCE_DISTANCE, 1.0f);
        std::vector<float> leftOutput(2048 * 2, 0.0f);
        std::vector<float> rightOutput(2048 * 2, 0.0f);
        const auto renderDirection = [&](float x, std::vector<float>& samples) {
            alSourceStop(source);
            alSource3f(source, AL_POSITION, x, 0.0f, -1.0f);
            alSourcePlay(source);
            std::fill(samples.begin(), samples.end(), 0.0f);
            if (render) render(efx.device(), samples.data(), 2048);
        };
        renderDirection(-1.0f, leftOutput);
        renderDirection(1.0f, rightOutput);
        double leftEarFromLeft = 0.0, rightEarFromLeft = 0.0;
        double leftEarFromRight = 0.0, rightEarFromRight = 0.0;
        for (std::size_t frame = 0; frame < 1024; ++frame) {
            const double ll = leftOutput[frame * 2];
            const double lr = leftOutput[frame * 2 + 1];
            const double rl = rightOutput[frame * 2];
            const double rr = rightOutput[frame * 2 + 1];
            leftEarFromLeft += ll * ll;
            rightEarFromLeft += lr * lr;
            leftEarFromRight += rl * rl;
            rightEarFromRight += rr * rr;
        }
        directional = render && source != 0 && buffer != 0 &&
            leftEarFromLeft > rightEarFromLeft * 1.05 &&
            rightEarFromRight > leftEarFromRight * 1.05 &&
            alGetError() == AL_NO_ERROR && alcGetError(efx.device()) == ALC_NO_ERROR;
        if (source) alDeleteSources(1, &source);
        if (buffer) alDeleteBuffers(1, &buffer);
        efx.restoreCurrent(previous);
        if (!directional) {
            std::fprintf(stderr,
                "OpenAL Soft HRTF did not yield mirrored left/right cues "
                "(L %.6g/%.6g, R %.6g/%.6g)\n",
                leftEarFromLeft, rightEarFromLeft,
                leftEarFromRight, rightEarFromRight);
        }
    }
    efx.shutdown();
    if (extension && !enabled) {
        std::fprintf(stderr, "ALC_SOFT_HRTF advertised but requested context did not enable it\n");
        return false;
    }
    if (!noError) std::fprintf(stderr, "OpenAL Soft HRTF context left an ALC error\n");
    return noError && directional;
}

bool run() {
    if (!verifyRequestedHrtfContext()) return false;
    if (!alcIsExtensionPresent(nullptr, "ALC_SOFT_loopback")) return false;
    auto openLoopback = reinterpret_cast<OpenLoopbackFn>(
        alcGetProcAddress(nullptr, "alcLoopbackOpenDeviceSOFT"));
    if (!openLoopback) return false;
    ALCdevice* device = openLoopback(nullptr);
    if (!device) return false;

    auto supports = reinterpret_cast<FormatSupportedFn>(
        alcGetProcAddress(device, "alcIsRenderFormatSupportedSOFT"));
    auto render = reinterpret_cast<RenderSamplesFn>(
        alcGetProcAddress(device, "alcRenderSamplesSOFT"));
    if (!supports || !render || !alcIsExtensionPresent(device, "ALC_EXT_EFX") ||
        !supports(device, 48000, ALC_STEREO_SOFT, ALC_FLOAT_SOFT)) {
        alcCloseDevice(device);
        return false;
    }

    const ALCint attributes[] = {
        ALC_FORMAT_CHANNELS_SOFT, ALC_STEREO_SOFT,
        ALC_FORMAT_TYPE_SOFT, ALC_FLOAT_SOFT,
        ALC_FREQUENCY, 48000,
        0
    };
    ALCcontext* context = alcCreateContext(device, attributes);
    if (!context || !alcMakeContextCurrent(context)) {
        if (context) alcDestroyContext(context);
        alcCloseDevice(device);
        return false;
    }

    ALuint effect = 0, slot = 0, filter = 0, source = 0, buffer = 0;
    alGenEffects(1, &effect);
    alEffecti(effect, AL_EFFECT_TYPE, AL_EFFECT_REVERB);
    alEffectf(effect, AL_REVERB_GAIN, 1.0f);
    alEffectf(effect, AL_REVERB_DECAY_TIME, 1.5f);
    alGenAuxiliaryEffectSlots(1, &slot);
    alAuxiliaryEffectSloti(slot, AL_EFFECTSLOT_EFFECT, static_cast<ALint>(effect));
    alGenFilters(1, &filter);
    alFilteri(filter, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
    alFilterf(filter, AL_LOWPASS_GAIN, 0.0f);
    alFilterf(filter, AL_LOWPASS_GAINHF, 0.0f);
    alGenSources(1, &source);
    alSourcei(source, AL_DIRECT_FILTER, static_cast<ALint>(filter));
    alSourcei(source, AL_SOURCE_RELATIVE, AL_TRUE);
    alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slot), 0, AL_FILTER_NULL);
    alGenBuffers(1, &buffer);

    constexpr std::size_t inputFrames = 512;
    constexpr std::size_t outputFrames = 4096;
    std::array<float, inputFrames * 2> impulse{};
    impulse[0] = 0.7f;
    impulse[1] = 0.7f;
    std::vector<float> output(outputFrames * 2, 0.0f);
    alBufferData(buffer, AL_FORMAT_STEREO_FLOAT32, impulse.data(),
                 static_cast<ALsizei>(impulse.size() * sizeof(float)), 48000);
    alSourceQueueBuffers(source, 1, &buffer);
    alSourcePlay(source);
    render(device, output.data(), static_cast<ALCsizei>(outputFrames));

    double energy = 0.0;
    for (std::size_t i = inputFrames * 2; i < output.size(); ++i)
        energy += static_cast<double>(output[i]) * output[i];
    const bool ok = alGetError() == AL_NO_ERROR && alcGetError(device) == ALC_NO_ERROR &&
                    std::isfinite(energy) && energy > 1.0e-8;

    alSourceStop(source);
    if (source) alDeleteSources(1, &source);
    if (buffer) alDeleteBuffers(1, &buffer);
    if (filter) alDeleteFilters(1, &filter);
    if (slot) alDeleteAuxiliaryEffectSlots(1, &slot);
    if (effect) alDeleteEffects(1, &effect);
    alcMakeContextCurrent(nullptr);
    alcDestroyContext(context);
    alcCloseDevice(device);
    if (!ok) std::fprintf(stderr, "OpenAL Soft EFX loopback produced no wet tail (energy=%g)\n", energy);
    return ok;
}
}

int main() { return run() ? 0 : 1; }
