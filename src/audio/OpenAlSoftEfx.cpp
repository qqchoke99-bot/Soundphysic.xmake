#include "OpenAlSoftEfx.hpp"

#include <AL/alext.h>
#include <AL/efx.h>
#include <algorithm>

namespace sprbedrock::audio {
namespace {
using LoopbackOpenFn = ALCdevice* (*)(const ALCchar*);
using RenderFormatFn = ALCboolean (*)(ALCdevice*, ALCsizei, ALCenum, ALCenum);
using RenderSamplesFn = void (*)(ALCdevice*, ALCvoid*, ALCsizei);
}

OpenAlSoftEfx::~OpenAlSoftEfx() { shutdown(); }

bool OpenAlSoftEfx::initializeLoopback(int rate) noexcept {
    if (ready()) return true;
    // Bedrock's FMOD format is the sole rate authority; zero/unknown is rejected.
    if (rate < 8000 || rate > 192000) return false;
    if (!alcIsExtensionPresent(nullptr, "ALC_SOFT_loopback")) return false;

    auto openLoopback = reinterpret_cast<LoopbackOpenFn>(
        alcGetProcAddress(nullptr, "alcLoopbackOpenDeviceSOFT"));
    if (!openLoopback) return false;
    device_ = openLoopback(nullptr);
    if (!device_) return false;

    auto supportsFormat = reinterpret_cast<RenderFormatFn>(
        alcGetProcAddress(device_, "alcIsRenderFormatSupportedSOFT"));
    auto renderSamples = reinterpret_cast<RenderSamplesFn>(
        alcGetProcAddress(device_, "alcRenderSamplesSOFT"));
    if (!supportsFormat || !renderSamples ||
        !supportsFormat(device_, rate, ALC_STEREO_SOFT, ALC_FLOAT_SOFT) ||
        !alcIsExtensionPresent(device_, "ALC_EXT_EFX")) {
        shutdown();
        return false;
    }

    // ALC_MAX_AUXILIARY_SENDS must be REQUESTED. It is not something a context
    // inherits at a usable size: the loopback device's default is 2, and querying it
    // after creating a context without the attribute returns 2 - which is what this
    // code used to do, silently, while the send layout assumed 4.
    //
    // Measured on the vendored OpenAL Soft 1.25.2:
    //     device default                           = 2
    //     context WITHOUT the attribute            = 2
    //     context WITH ALC_MAX_AUXILIARY_SENDS = 4 = 4
    //
    // With only 2 sends per source this render can feed TWO effects, and the send
    // layout is: 0 = reverb band 0, 1 = Echo, 2 = reverb band 1, 3 = reverb bands 2/3.
    // So bands 1, 2 and 3 - the 0.55 s, 1.68 s and 4.14 s decays, i.e. every part of
    // the reverb that makes a tail - were dropped, leaving only band 0 (0.15 s) plus
    // Echo. A short diffuse burst followed by a discrete repeat is exactly what the
    // device reported as "more like multi echo, no reverb decay".
    //
    // The Java original does request it, in LibraryMixin:
    //     buffer.put(EXTEfx.ALC_MAX_AUXILIARY_SENDS).put(4).put(0);
    const ALCint attributes[] = {
        ALC_FORMAT_CHANNELS_SOFT, ALC_STEREO_SOFT,
        ALC_FORMAT_TYPE_SOFT, ALC_FLOAT_SOFT,
        ALC_FREQUENCY, rate,
        ALC_MAX_AUXILIARY_SENDS, static_cast<ALCint>(kAuxSends),
        0
    };
    context_ = alcCreateContext(device_, attributes);
    if (!context_) {
        shutdown();
        return false;
    }

    const ALCcontext* previous = alcGetCurrentContext();
    if (!alcMakeContextCurrent(context_)) {
        shutdown();
        return false;
    }

    alcGetIntegerv(device_, ALC_MAX_AUXILIARY_SENDS, 1, &maxAuxSends_);
    const bool resourcesOk = createEfxResources();
    // Never steal FMOD/game's calling-thread current context after setup.
    alcMakeContextCurrent(const_cast<ALCcontext*>(previous));
    if (!resourcesOk) {
        shutdown();
        return false;
    }
    outputRate_ = rate;
    loopback_ = true;
    return true;
}

bool OpenAlSoftEfx::initializePhysical(const char* deviceName, int requestedRate) noexcept {
    if (ready()) return true;
    if (requestedRate < 0 || requestedRate > 192000 ||
        (requestedRate != 0 && requestedRate < 8000)) return false;
    device_ = alcOpenDevice(deviceName);
    if (!device_ || !alcIsExtensionPresent(device_, "ALC_EXT_EFX")) {
        shutdown();
        return false;
    }

    // Ask for the full send count here too. Without the attribute the context gets
    // the device default of 2, and bands 1/2/3 of the reverb have nowhere to go.
    ALCint attributes[6]{};
    std::size_t index = 0;
    if (requestedRate != 0) {
        attributes[index++] = ALC_FREQUENCY;
        attributes[index++] = requestedRate;
    }
    attributes[index++] = ALC_MAX_AUXILIARY_SENDS;
    attributes[index++] = static_cast<ALCint>(kAuxSends);
    attributes[index++] = 0;
    context_ = alcCreateContext(device_, attributes);
    if (!context_) {
        shutdown();
        return false;
    }

    ALCcontext* previous = alcGetCurrentContext();
    if (!alcMakeContextCurrent(context_)) {
        shutdown();
        return false;
    }
    ALCint actualRate = 0;
    alcGetIntegerv(device_, ALC_FREQUENCY, 1, &actualRate);
    alcGetIntegerv(device_, ALC_MAX_AUXILIARY_SENDS, 1, &maxAuxSends_);
    const bool resourcesOk = actualRate >= 8000 && actualRate <= 192000 &&
                             createEfxResources();
    alcMakeContextCurrent(previous);
    if (!resourcesOk) {
        shutdown();
        return false;
    }
    outputRate_ = actualRate;
    loopback_ = false;
    return true;
}

ALCcontext* OpenAlSoftEfx::makeCurrent() noexcept {
    ALCcontext* previous = alcGetCurrentContext();
    if (!context_ || !alcMakeContextCurrent(context_)) return nullptr;
    return previous;
}

void OpenAlSoftEfx::restoreCurrent(ALCcontext* previous) noexcept {
    if (alcGetCurrentContext() == context_) alcMakeContextCurrent(previous);
}

bool OpenAlSoftEfx::configureReverbBands(const spr::SoundPhysicsConfig& config) noexcept {
    if (!ready() || alcGetCurrentContext() != context_) return false;
    while (alGetError() != AL_NO_ERROR) {}
    const auto bands = spr::makeReverbBands(config);
    for (std::size_t i = 0; i < kReverbBands; ++i) {
        const auto& p = bands[i];
        alEffecti(reverbs_[i], AL_EFFECT_TYPE, AL_EFFECT_EAXREVERB);
        alEffectf(reverbs_[i], AL_EAXREVERB_DECAY_TIME, p.decayTime);
        alEffectf(reverbs_[i], AL_EAXREVERB_DENSITY, p.density);
        alEffectf(reverbs_[i], AL_EAXREVERB_DIFFUSION, p.diffusion);
        alEffectf(reverbs_[i], AL_EAXREVERB_GAIN, p.gain);
        alEffectf(reverbs_[i], AL_EAXREVERB_GAINHF, p.gainHF);
        alEffectf(reverbs_[i], AL_EAXREVERB_DECAY_HFRATIO, p.decayHFRatio);
        alEffectf(reverbs_[i], AL_EAXREVERB_REFLECTIONS_GAIN, p.reflectionsGain);
        alEffectf(reverbs_[i], AL_EAXREVERB_REFLECTIONS_DELAY, p.reflectionsDelay);
        alEffectf(reverbs_[i], AL_EAXREVERB_LATE_REVERB_GAIN, p.lateReverbGain);
        alEffectf(reverbs_[i], AL_EAXREVERB_LATE_REVERB_DELAY, p.lateReverbDelay);
        alEffectf(reverbs_[i], AL_EAXREVERB_AIR_ABSORPTION_GAINHF, p.airAbsorptionGainHF);
        alEffectf(reverbs_[i], AL_EAXREVERB_ROOM_ROLLOFF_FACTOR, p.roomRolloffFactor);
    }
    return alGetError() == AL_NO_ERROR;
}

// Echo parameters live on the effect; the send gain rides on a dedicated filter so
// the dry path is never touched.
void OpenAlSoftEfx::alsource_setEcho(ALuint source, const spr::AcousticResult& e) noexcept {
    alEffectf(echo_, AL_ECHO_DELAY, std::clamp(e.echoDelay, 0.001f, 0.207f));
    alEffectf(echo_, AL_ECHO_LRDELAY, std::clamp(e.echoLrDelay, 0.0f, 0.404f));
    alEffectf(echo_, AL_ECHO_DAMPING, std::clamp(e.echoDamping, 0.0f, 0.99f));
    alEffectf(echo_, AL_ECHO_FEEDBACK, std::clamp(e.echoFeedback, 0.0f, 1.0f));
    alEffectf(echo_, AL_ECHO_SPREAD, std::clamp(e.echoSpread, -1.0f, 1.0f));
    alFilterf(echoFilter_, AL_LOWPASS_GAIN, std::clamp(e.echoSendGain, 0.0f, 1.0f));
    alFilterf(echoFilter_, AL_LOWPASS_GAINHF, std::clamp(e.sendCutoff[1], 0.0f, 1.0f));
    alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(echoSlot_), 1,
               static_cast<ALint>(echoFilter_));
}

bool OpenAlSoftEfx::applySource(ALuint source, const spr::AcousticResult& e) noexcept {
    if (!ready() || alcGetCurrentContext() != context_ || source == 0) return false;
    while (alGetError() != AL_NO_ERROR) {}
    alFilterf(directFilter_, AL_LOWPASS_GAIN, std::clamp(e.directGain, 0.0f, 1.0f));
    alFilterf(directFilter_, AL_LOWPASS_GAINHF, std::clamp(e.directCutoff, 0.0f, 1.0f));
    alSourcei(source, AL_DIRECT_FILTER, static_cast<ALint>(directFilter_));
    alSource3f(source, AL_POSITION, static_cast<ALfloat>(e.effectiveSource.x),
               static_cast<ALfloat>(e.effectiveSource.y), static_cast<ALfloat>(e.effectiveSource.z));
    alSourcef(source, AL_AIR_ABSORPTION_FACTOR, std::clamp(e.airAbsorption, 0.0f, 10.0f));

    // Send assignment is by priority, not fixed index: a device may expose as few
    // as two auxiliary sends (the host loopback device does), so gating any effect
    // behind ">= 3 sends" silently dropped it.
    //
    //   send 0 -> reverb band 0
    //   send 1 -> dedicated Echo slot
    //   send 2 -> reverb band 1
    //   send 3 -> reverb bands 2/3
    const int sends = maxAuxSends_;
    if (sends >= 1) {
        alFilterf(sendFilters_[0], AL_LOWPASS_GAIN, std::clamp(e.sendGain[0], 0.0f, 1.0f));
        alFilterf(sendFilters_[0], AL_LOWPASS_GAINHF, std::clamp(e.sendCutoff[0], 0.0f, 1.0f));
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[0]), 0,
                   static_cast<ALint>(sendFilters_[0]));
    }
    if (sends >= 2 && echoSlot_ != 0) {
        alsource_setEcho(source, e);
    }
    if (sends >= 3) {
        alFilterf(sendFilters_[1], AL_LOWPASS_GAIN, std::clamp(e.sendGain[1], 0.0f, 1.0f));
        alFilterf(sendFilters_[1], AL_LOWPASS_GAINHF, std::clamp(e.sendCutoff[1], 0.0f, 1.0f));
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[1]), 2,
                   static_cast<ALint>(sendFilters_[1]));
    }
    if (sends >= 4) {
        alFilterf(sendFilters_[2], AL_LOWPASS_GAIN, std::clamp(e.sendGain[2], 0.0f, 1.0f));
        alFilterf(sendFilters_[2], AL_LOWPASS_GAINHF, std::clamp(e.sendCutoff[2], 0.0f, 1.0f));
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[2]), 3,
                   static_cast<ALint>(sendFilters_[2]));
    }
    return alGetError() == AL_NO_ERROR;
}

namespace {
// Borrowed handles for the per-source renderer. Written under the worker's ownership
// of the context and read from the same thread only.
ALuint g_sharedReverbSlot = 0;
ALuint g_sharedEchoSlot = 0;
ALuint g_sharedEchoFilter = 0;
}  // namespace

ALuint OpenAlSoftEfx::sharedReverbSlot() noexcept { return g_sharedReverbSlot; }
ALuint OpenAlSoftEfx::sharedEchoSlot() noexcept { return g_sharedEchoSlot; }
ALuint OpenAlSoftEfx::sharedEchoFilter() noexcept { return g_sharedEchoFilter; }

bool OpenAlSoftEfx::wireLoopbackSource(ALuint source, float reverbGain,
                                       float echoGain) noexcept {
    if (!ready() || alcGetCurrentContext() != context_ || source == 0) return false;
    while (alGetError() != AL_NO_ERROR) {}

    // Use per-send filters for every wired reverb path. Effect gain is an output
    // control and would mute an already-running tail when the source send falls.
    if (maxAuxSends_ >= 1 && slots_[0] != 0) {
        alFilterf(sendFilters_[0], AL_LOWPASS_GAIN, std::clamp(reverbGain, 0.0f, 1.0f));
        alFilterf(sendFilters_[0], AL_LOWPASS_GAINHF, 1.0f);
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[0]), 0,
                   static_cast<ALint>(sendFilters_[0]));
    }
    if (maxAuxSends_ >= 2 && echoSlot_ != 0) {
        alFilterf(echoFilter_, AL_LOWPASS_GAIN, std::clamp(echoGain, 0.0f, 1.0f));
        alFilterf(echoFilter_, AL_LOWPASS_GAINHF, std::clamp(echoGain, 0.0f, 1.0f));
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(echoSlot_), 1,
                   static_cast<ALint>(echoFilter_));
    }
    if (maxAuxSends_ >= 3 && slots_[1] != 0) {
        alFilterf(sendFilters_[1], AL_LOWPASS_GAIN, 0.0f);
        alFilterf(sendFilters_[1], AL_LOWPASS_GAINHF, 1.0f);
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[1]), 2,
                   static_cast<ALint>(sendFilters_[1]));
    }
    if (maxAuxSends_ >= 4 && slots_[2] != 0) {
        alFilterf(sendFilters_[2], AL_LOWPASS_GAIN, 0.0f);
        alFilterf(sendFilters_[2], AL_LOWPASS_GAINHF, 1.0f);
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[2]), 3,
                   static_cast<ALint>(sendFilters_[2]));
    }
    reverbSendGain_ = std::clamp(reverbGain, 0.0f, 1.0f);
    echoSendGain_ = std::clamp(echoGain, 0.0f, 1.0f);
    g_sharedReverbSlot = slots_[0];
    g_sharedEchoSlot = echoSlot_;
    g_sharedEchoFilter = echoFilter_;
    return alGetError() == AL_NO_ERROR;
}

bool OpenAlSoftEfx::applyLoopbackAcoustics(ALuint source, const spr::AcousticResult& e,
                                           float wet) noexcept {
    if (!ready() || alcGetCurrentContext() != context_ || source == 0) return false;
    while (alGetError() != AL_NO_ERROR) {}

    alFilterf(directFilter_, AL_LOWPASS_GAIN, std::clamp(e.directGain, 0.0f, 1.0f));
    alFilterf(directFilter_, AL_LOWPASS_GAINHF, std::clamp(e.directCutoff, 0.0f, 1.0f));
    alSourcei(source, AL_DIRECT_FILTER, static_cast<ALint>(directFilter_));

    const float scale = std::clamp(wet, 0.0f, 1.0f);
    const int sends = maxAuxSends_;
    if (sends >= 1 && sendFilters_[0] != 0) {
        const float gain = std::clamp(e.sendGain[0] * scale, 0.0f, 1.0f);
        alFilterf(sendFilters_[0], AL_LOWPASS_GAIN, gain);
        alFilterf(sendFilters_[0], AL_LOWPASS_GAINHF,
                  std::clamp(e.sendCutoff[0], 0.0f, 1.0f));
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[0]), 0,
                   static_cast<ALint>(sendFilters_[0]));
        reverbSendGain_ = gain;
    }
    if (sends >= 2 && echoSlot_ != 0) {
        // This updates delay/feedback but the send filter alone controls new echo
        // input; a zero send therefore does not rewrite the reverb return or its tail.
        alsource_setEcho(source, e);
    }
    if (sends >= 3 && sendFilters_[1] != 0) {
        const float gain = std::clamp(e.sendGain[1] * scale, 0.0f, 1.0f);
        alFilterf(sendFilters_[1], AL_LOWPASS_GAIN, gain);
        alFilterf(sendFilters_[1], AL_LOWPASS_GAINHF,
                  std::clamp(e.sendCutoff[1], 0.0f, 1.0f));
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[1]), 2,
                   static_cast<ALint>(sendFilters_[1]));
    }
    if (sends >= 4 && sendFilters_[2] != 0) {
        const float gain = std::clamp(e.sendGain[2] * scale, 0.0f, 1.0f);
        alFilterf(sendFilters_[2], AL_LOWPASS_GAIN, gain);
        alFilterf(sendFilters_[2], AL_LOWPASS_GAINHF,
                  std::clamp(e.sendCutoff[2], 0.0f, 1.0f));
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[2]), 3,
                   static_cast<ALint>(sendFilters_[2]));
    }
    return alGetError() == AL_NO_ERROR;
}

bool OpenAlSoftEfx::applyReverbShape(float decaySeconds, float density,
                                     float gainHF) noexcept {
    if (!ready() || alcGetCurrentContext() != context_) return false;
    // AL_EAXREVERB_MIN/MAX_DECAY_TIME is 0.1..20.0 and the setter is a plain range
    // check, so any decay inside it is accepted - there is no need for a custom DSP to
    // get a long tail. Clamped here only so an out-of-range value cannot make every
    // subsequent alEffectf fail with AL_INVALID_VALUE and leave the room stale.
    const float decay = std::clamp(decaySeconds, 0.1f, 20.0f);
    const float dens = std::clamp(density, 0.0f, 1.0f);
    const float hf = std::clamp(gainHF, 0.0f, 1.0f);
    for (std::size_t i = 0; i < kReverbBands; ++i) {
        if (reverbs_[i] == 0) continue;
        alEffectf(reverbs_[i], AL_EAXREVERB_DECAY_TIME, decay);
        alEffectf(reverbs_[i], AL_EAXREVERB_DENSITY, dens);
        alEffectf(reverbs_[i], AL_EAXREVERB_GAINHF, hf);
    }
    roomDecay_ = decay;
    roomDensity_ = dens;
    return alGetError() == AL_NO_ERROR;
}

bool OpenAlSoftEfx::applySilentSends(ALuint source) noexcept {
    if (!ready() || alcGetCurrentContext() != context_ || source == 0) return false;
    // Mute only the incoming sends. Do not set reverb effect gain/decay or echo
    // feedback to zero: those are output-state controls and would truncate tails.
    for (std::size_t i = 0; i < sendFilters_.size(); ++i) {
        if (sendFilters_[i] == 0) continue;
        alFilterf(sendFilters_[i], AL_LOWPASS_GAIN, 0.0f);
    }
    if (maxAuxSends_ >= 1 && slots_[0] != 0)
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[0]), 0,
                   static_cast<ALint>(sendFilters_[0]));
    if (maxAuxSends_ >= 2 && echoFilter_ != 0) {
        alFilterf(echoFilter_, AL_LOWPASS_GAIN, 0.0f);
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(echoSlot_), 1,
                   static_cast<ALint>(echoFilter_));
    }
    if (maxAuxSends_ >= 3 && slots_[1] != 0)
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[1]), 2,
                   static_cast<ALint>(sendFilters_[1]));
    if (maxAuxSends_ >= 4 && slots_[2] != 0)
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[2]), 3,
                   static_cast<ALint>(sendFilters_[2]));
    reverbSendGain_ = 0.0f;
    echoSendGain_ = 0.0f;
    return alGetError() == AL_NO_ERROR;
}

bool OpenAlSoftEfx::setEchoSendGain(ALuint source, float gain) noexcept {
    if (!ready() || alcGetCurrentContext() != context_ || source == 0) return false;
    const float level = std::clamp(gain, 0.0f, 1.0f);
    // Changing a filter is cheap and does not restart the source; it is the only
    // per-send level EFX exposes, and it leaves the dry path untouched.
    alFilterf(echoFilter_, AL_LOWPASS_GAIN, level);
    alFilterf(echoFilter_, AL_LOWPASS_GAINHF, level);
    alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(echoSlot_), 1,
               static_cast<ALint>(echoFilter_));
    echoSendGain_ = level;
    return alGetError() == AL_NO_ERROR;
}

OpenAlSoftEfx::SendWiring OpenAlSoftEfx::inspectWiring(ALuint source) noexcept {
    SendWiring wiring;
    wiring.auxiliarySends = maxAuxSends_;
    wiring.echoSlotValid = echoSlot_ != 0;
    wiring.reverbSlotValid = slots_[0] != 0;
    wiring.echoSendGain = echoSendGain_;
    if (!ready() || alcGetCurrentContext() != context_ || source == 0) {
        wiring.lastError = AL_INVALID_OPERATION;
        return wiring;
    }
    while (alGetError() != AL_NO_ERROR) {}
    if (echoSlot_ != 0 && maxAuxSends_ >= 2) wiring.echoSendIndex = 1;
    if (slots_[0] != 0 && maxAuxSends_ >= 1) {
        wiring.reverbSendIndex = 0;
        ALfloat effectGain = 0.0f;
        alGetEffectf(reverbs_[0], AL_EAXREVERB_GAIN, &effectGain);
        wiring.reverbSendGain = effectGain;
    }
    wiring.lastError = alGetError();
    return wiring;
}

bool OpenAlSoftEfx::createEfxResources() noexcept {
    while (alGetError() != AL_NO_ERROR) {}
    alGenEffects(static_cast<ALsizei>(reverbs_.size()), reverbs_.data());
    alGenAuxiliaryEffectSlots(static_cast<ALsizei>(slots_.size()), slots_.data());
    alGenFilters(1, &directFilter_);
    alGenFilters(static_cast<ALsizei>(sendFilters_.size()), sendFilters_.data());
    alGenEffects(1, &echo_);
    alGenAuxiliaryEffectSlots(1, &echoSlot_);
    alGenFilters(1, &echoFilter_);
    if (alGetError() != AL_NO_ERROR || !reverbs_[0] || !slots_[0] ||
        !directFilter_ || !sendFilters_[0] || !echo_ || !echoSlot_ || !echoFilter_)
        return false;
    alEffecti(echo_, AL_EFFECT_TYPE, AL_EFFECT_ECHO);
    alAuxiliaryEffectSloti(echoSlot_, AL_EFFECTSLOT_EFFECT, static_cast<ALint>(echo_));
    alAuxiliaryEffectSloti(echoSlot_, AL_EFFECTSLOT_AUXILIARY_SEND_AUTO, AL_TRUE);
    alFilteri(echoFilter_, AL_FILTER_TYPE, AL_FILTER_LOWPASS);

    for (std::size_t i = 0; i < kReverbBands; ++i) {
        alEffecti(reverbs_[i], AL_EFFECT_TYPE, AL_EFFECT_EAXREVERB);
        alAuxiliaryEffectSloti(slots_[i], AL_EFFECTSLOT_EFFECT,
                               static_cast<ALint>(reverbs_[i]));
        alAuxiliaryEffectSloti(slots_[i], AL_EFFECTSLOT_AUXILIARY_SEND_AUTO, AL_TRUE);
        alFilteri(sendFilters_[i], AL_FILTER_TYPE, AL_FILTER_LOWPASS);
    }
    alFilteri(directFilter_, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
    return alGetError() == AL_NO_ERROR;
}

void OpenAlSoftEfx::destroyEfxResources() noexcept {
    if (!context_ || alcGetCurrentContext() != context_) return;
    if (sendFilters_[0]) alDeleteFilters(static_cast<ALsizei>(sendFilters_.size()), sendFilters_.data());
    if (directFilter_) alDeleteFilters(1, &directFilter_);
    if (echoFilter_) alDeleteFilters(1, &echoFilter_);
    if (echoSlot_) alDeleteAuxiliaryEffectSlots(1, &echoSlot_);
    if (echo_) alDeleteEffects(1, &echo_);
    if (slots_[0]) alDeleteAuxiliaryEffectSlots(static_cast<ALsizei>(slots_.size()), slots_.data());
    if (reverbs_[0]) alDeleteEffects(static_cast<ALsizei>(reverbs_.size()), reverbs_.data());
    sendFilters_.fill(0);
    slots_.fill(0);
    reverbs_.fill(0);
    directFilter_ = 0;
    echo_ = 0;
    echoSlot_ = 0;
    echoFilter_ = 0;
}

void OpenAlSoftEfx::shutdown() noexcept {
    ALCcontext* previous = alcGetCurrentContext();
    const bool alreadyCurrent = context_ && previous == context_;
    if (context_ && !alreadyCurrent) alcMakeContextCurrent(context_);
    destroyEfxResources();
    if (context_) {
        if (alcGetCurrentContext() == context_) alcMakeContextCurrent(alreadyCurrent ? nullptr : previous);
        alcDestroyContext(context_);
    }
    context_ = nullptr;
    if (device_) alcCloseDevice(device_);
    device_ = nullptr;
    maxAuxSends_ = 0;
    outputRate_ = 0;
    loopback_ = false;
    slots_.fill(0);
    reverbs_.fill(0);
    sendFilters_.fill(0);
    directFilter_ = 0;
    echo_ = 0;
    echoSlot_ = 0;
    echoFilter_ = 0;
}

} // namespace sprbedrock::audio
