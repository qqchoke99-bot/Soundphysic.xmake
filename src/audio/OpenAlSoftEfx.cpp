#include "OpenAlSoftEfx.hpp"

#include <AL/alext.h>
#include <AL/efx.h>
#include <algorithm>
#include <cmath>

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
        // OpenAL EFX copies effect properties into the slot on attach; commit each
        // configured SPR reverb band so the slot does not stay on generic defaults.
        if (slots_[i] != 0)
            alAuxiliaryEffectSloti(slots_[i], AL_EFFECTSLOT_EFFECT,
                                   static_cast<ALint>(reverbs_[i]));
    }
    roomDecay_ = 0.0f;
    roomDensity_ = 0.0f;
    roomGainHF_ = -1.0f;
    return alGetError() == AL_NO_ERROR;
}

bool OpenAlSoftEfx::configureLoopbackVoicing(const spr::SoundPhysicsConfig& config) noexcept {
    if (!configureReverbBands(config)) return false;
    while (alGetError() != AL_NO_ERROR) {}
    const auto c = spr::validated(config);
    const float scale = std::clamp(c.reverbGain, 0.1f, 1.30f);
    // Upstream ReverbParams.java assumes distance-attenuated per-source dry audio,
    // which yields {0.12, 0.18, 0.30, 0.24} slot gains (-18..-10 dB). On the master
    // wet-only return, all 4 EAX reverb bands run simultaneously and integrate steady-
    // state energy linearly with T60. Calibrate the 4 bands for warm, natural, clearly
    // audible room & cave presence while keeping sustained big-cave game volume smooth
    // and un-hyped, and place Echo gently beneath the diffuse reverb tail.
    constexpr std::array<float, kReverbBands> kLoopbackGain{0.60f, 0.70f, 0.80f, 0.74f};
    constexpr std::array<float, kReverbBands> kEarlyGain{2.35f, 1.00f, 0.52f, 0.28f};
    constexpr std::array<float, kReverbBands> kLateGain{1.85f, 2.08f, 2.25f, 2.22f};
    for (std::size_t i = 0; i < kReverbBands; ++i) {
        if (reverbs_[i] == 0) continue;
        alEffectf(reverbs_[i], AL_EAXREVERB_GAIN,
                  std::clamp(kLoopbackGain[i] * scale, 0.0f, 1.0f));
        alEffectf(reverbs_[i], AL_EAXREVERB_REFLECTIONS_GAIN, kEarlyGain[i]);
        alEffectf(reverbs_[i], AL_EAXREVERB_LATE_REVERB_GAIN, kLateGain[i]);
        alEffectf(reverbs_[i], AL_EAXREVERB_DIFFUSION, 1.0f);
        if (slots_[i] != 0) {
            alAuxiliaryEffectSloti(slots_[i], AL_EFFECTSLOT_EFFECT,
                                   static_cast<ALint>(reverbs_[i]));
            alAuxiliaryEffectSlotf(slots_[i], AL_EFFECTSLOT_GAIN, 1.0f);
        }
    }
    if (echoSlot_ != 0) {
        // OpenAL Soft's EchoState mixes two full delay taps per pass; 0.72f slot gain
        // keeps distant cave/canyon echo gently audible (~8..15 dB beneath diffuse
        // reverb) without inflating big-cave loudness or clipping.
        alAuxiliaryEffectSlotf(echoSlot_, AL_EFFECTSLOT_GAIN, 0.72f);
    }
    return alGetError() == AL_NO_ERROR;
}

// Echo parameters live on the effect; the send gain rides on a dedicated filter so
// the dry path is never touched.
void OpenAlSoftEfx::alsource_setEcho(ALuint source, const spr::AcousticResult& e) noexcept {
    const float sendGain =
        std::isfinite(e.echoSendGain) ? std::clamp(e.echoSendGain, 0.0f, 1.0f) : 0.0f;
    const float sendHf =
        std::isfinite(e.sendCutoff[1]) ? std::clamp(e.sendCutoff[1], 0.0f, 1.0f) : 1.0f;
    // Update the Echo effect slot only when new echo input is active. While echo is
    // already sounding (echoSendGain_ > 0), apply an 18 ms hysteresis on tap delays
    // because OpenAL Soft updates mDelayTap without crossfading, and small 500 ms tap
    // jumps inside an active feedback buffer cause audible zipper distortion.
    if (sendGain > 1.0e-5f) {
        const float delay =
            std::isfinite(e.echoDelay) ? std::clamp(e.echoDelay, 0.001f, 0.207f) : 0.10f;
        const float lrDelay =
            std::isfinite(e.echoLrDelay) ? std::clamp(e.echoLrDelay, 0.0f, 0.404f) : 0.08f;
        const float damping =
            std::isfinite(e.echoDamping) ? std::clamp(e.echoDamping, 0.0f, 0.99f) : 0.70f;
        const float feedback =
            std::isfinite(e.echoFeedback) ? std::clamp(e.echoFeedback, 0.0f, 0.45f) : 0.0f;
        const float spread =
            std::isfinite(e.echoSpread) ? std::clamp(e.echoSpread, -1.0f, 1.0f) : -0.35f;
        const bool initialOrSilent =
            committedEchoDelay_ < 0.0f || echoSendGain_ <= 1.0e-4f;
        const float delayTol = initialOrSilent ? 1.0e-3f : 0.018f;
        const float paramTol = initialOrSilent ? 1.0e-3f : 0.025f;
        const bool changed = std::abs(delay - committedEchoDelay_) > delayTol ||
                             std::abs(lrDelay - committedEchoLrDelay_) > delayTol ||
                             std::abs(damping - committedEchoDamping_) > paramTol ||
                             std::abs(feedback - committedEchoFeedback_) > paramTol ||
                             std::abs(spread - committedEchoSpread_) > paramTol;
        if (changed) {
            alEffectf(echo_, AL_ECHO_DELAY, delay);
            alEffectf(echo_, AL_ECHO_LRDELAY, lrDelay);
            alEffectf(echo_, AL_ECHO_DAMPING, damping);
            alEffectf(echo_, AL_ECHO_FEEDBACK, feedback);
            alEffectf(echo_, AL_ECHO_SPREAD, spread);
            alAuxiliaryEffectSloti(echoSlot_, AL_EFFECTSLOT_EFFECT, static_cast<ALint>(echo_));
            committedEchoDelay_ = delay;
            committedEchoLrDelay_ = lrDelay;
            committedEchoDamping_ = damping;
            committedEchoFeedback_ = feedback;
            committedEchoSpread_ = spread;
        }
    }
    alFilterf(echoFilter_, AL_LOWPASS_GAIN, sendGain);
    alFilterf(echoFilter_, AL_LOWPASS_GAINHF, sendHf);
    alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(echoSlot_), 1,
               static_cast<ALint>(echoFilter_));
    echoSendGain_ = sendGain;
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
    //   send 3 -> reverb band 2 (or combined 2/3 if device grants only 4 sends)
    //   send 4 -> reverb band 3 (independent long cavern band when sends >= 5)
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
    if (sends >= 5) {
        alFilterf(sendFilters_[2], AL_LOWPASS_GAIN, std::clamp(e.sendGain[2], 0.0f, 1.0f));
        alFilterf(sendFilters_[2], AL_LOWPASS_GAINHF, std::clamp(e.sendCutoff[2], 0.0f, 1.0f));
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[2]), 3,
                   static_cast<ALint>(sendFilters_[2]));
        alFilterf(sendFilters_[3], AL_LOWPASS_GAIN, std::clamp(e.sendGain[3], 0.0f, 1.0f));
        alFilterf(sendFilters_[3], AL_LOWPASS_GAINHF, std::clamp(e.sendCutoff[3], 0.0f, 1.0f));
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[3]), 4,
                   static_cast<ALint>(sendFilters_[3]));
    } else if (sends >= 4) {
        const float g2 = std::clamp(e.sendGain[2], 0.0f, 1.0f);
        const float g3 = std::clamp(e.sendGain[3], 0.0f, 1.0f);
        const float combined = std::clamp(std::max(g2, g3) + 0.25f * std::min(g2, g3), 0.0f, 1.0f);
        const float c2 = std::clamp(e.sendCutoff[2], 0.0f, 1.0f);
        const float c3 = std::clamp(e.sendCutoff[3], 0.0f, 1.0f);
        const float weightSum = g2 + g3;
        const float cutoff = weightSum > 1.0e-6f ? (g2 * c2 + g3 * c3) / weightSum : c2;
        alFilterf(sendFilters_[2], AL_LOWPASS_GAIN, combined);
        alFilterf(sendFilters_[2], AL_LOWPASS_GAINHF, std::clamp(cutoff, 0.0f, 1.0f));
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
    if (maxAuxSends_ >= 5 && slots_[3] != 0) {
        alFilterf(sendFilters_[3], AL_LOWPASS_GAIN, 0.0f);
        alFilterf(sendFilters_[3], AL_LOWPASS_GAINHF, 1.0f);
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[3]), 4,
                   static_cast<ALint>(sendFilters_[3]));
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

    const float directGain =
        std::isfinite(e.directGain) ? std::clamp(e.directGain, 0.0f, 1.0f) : 1.0f;
    const float directCutoff =
        std::isfinite(e.directCutoff) ? std::clamp(e.directCutoff, 0.0f, 1.0f) : 1.0f;
    alFilterf(directFilter_, AL_LOWPASS_GAIN, directGain);
    alFilterf(directFilter_, AL_LOWPASS_GAINHF, directCutoff);
    alSourcei(source, AL_DIRECT_FILTER, static_cast<ALint>(directFilter_));

    const float scale = std::isfinite(wet) ? std::clamp(wet, 0.0f, 1.0f) : 0.0f;
    const int sends = maxAuxSends_;
    float maxReverb = 0.0f;
    if (sends >= 1 && sendFilters_[0] != 0) {
        const float gain = std::clamp(e.sendGain[0] * scale, 0.0f, 1.0f);
        alFilterf(sendFilters_[0], AL_LOWPASS_GAIN, gain);
        alFilterf(sendFilters_[0], AL_LOWPASS_GAINHF,
                  std::clamp(e.sendCutoff[0], 0.0f, 1.0f));
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[0]), 0,
                   static_cast<ALint>(sendFilters_[0]));
        maxReverb = std::max(maxReverb, gain);
    }
    if (sends >= 2 && echoSlot_ != 0) {
        // Updates delay/feedback only when echo send is active; the send filter
        // controls new echo input without rewriting decaying tails on silence.
        alsource_setEcho(source, e);
    }
    if (sends >= 3 && sendFilters_[1] != 0) {
        const float gain = std::clamp(e.sendGain[1] * scale, 0.0f, 1.0f);
        alFilterf(sendFilters_[1], AL_LOWPASS_GAIN, gain);
        alFilterf(sendFilters_[1], AL_LOWPASS_GAINHF,
                  std::clamp(e.sendCutoff[1], 0.0f, 1.0f));
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[1]), 2,
                   static_cast<ALint>(sendFilters_[1]));
        maxReverb = std::max(maxReverb, gain);
    }
    if (sends >= 5 && sendFilters_[2] != 0 && sendFilters_[3] != 0) {
        // Independent late reverb (band 2 on send 3) and cavern bloom (band 3 on send 4)
        // so all 4 SPR EAX reverb buses bloom simultaneously without losing early/late width.
        const float g2 = std::clamp(e.sendGain[2] * scale, 0.0f, 1.0f);
        const float g3 = std::clamp(e.sendGain[3] * scale, 0.0f, 1.0f);
        alFilterf(sendFilters_[2], AL_LOWPASS_GAIN, g2);
        alFilterf(sendFilters_[2], AL_LOWPASS_GAINHF,
                  std::clamp(e.sendCutoff[2], 0.0f, 1.0f));
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[2]), 3,
                   static_cast<ALint>(sendFilters_[2]));
        alFilterf(sendFilters_[3], AL_LOWPASS_GAIN, g3);
        alFilterf(sendFilters_[3], AL_LOWPASS_GAINHF,
                  std::clamp(e.sendCutoff[3], 0.0f, 1.0f));
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[3]), 4,
                   static_cast<ALint>(sendFilters_[3]));
        maxReverb = std::max({maxReverb, g2, g3});
    } else if (sends >= 4 && sendFilters_[2] != 0) {
        // Fallback when device grants only 4 sends: combine SPR late bands 2 & 3 on send 3.
        const float g2 = std::clamp(e.sendGain[2] * scale, 0.0f, 1.0f);
        const float g3 = std::clamp(e.sendGain[3] * scale, 0.0f, 1.0f);
        const float gain = std::clamp(std::max(g2, g3) + 0.25f * std::min(g2, g3), 0.0f, 1.0f);
        const float c2 = std::clamp(e.sendCutoff[2], 0.0f, 1.0f);
        const float c3 = std::clamp(e.sendCutoff[3], 0.0f, 1.0f);
        const float weightSum = g2 + g3;
        const float cutoff = weightSum > 1.0e-6f ? (g2 * c2 + g3 * c3) / weightSum : c2;
        alFilterf(sendFilters_[2], AL_LOWPASS_GAIN, gain);
        alFilterf(sendFilters_[2], AL_LOWPASS_GAINHF, std::clamp(cutoff, 0.0f, 1.0f));
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[2]), 3,
                   static_cast<ALint>(sendFilters_[2]));
        maxReverb = std::max(maxReverb, gain);
    }
    reverbSendGain_ = maxReverb;
    return alGetError() == AL_NO_ERROR;
}

bool OpenAlSoftEfx::applyReverbShape(float decaySeconds, float density,
                                     float gainHF) noexcept {
    if (!ready() || alcGetCurrentContext() != context_) return false;
    if (!std::isfinite(decaySeconds) || !(decaySeconds > 0.0f)) return false;
    while (alGetError() != AL_NO_ERROR) {}
    const float decay = std::clamp(decaySeconds, 0.1f, 20.0f);
    const float dens = std::isfinite(density) ? std::clamp(density, 0.0f, 1.0f) : 0.0f;
    const float hf = std::isfinite(gainHF) ? std::clamp(gainHF, 0.0f, 1.0f) : 1.0f;
    if (std::abs(decay - roomDecay_) < 0.01f &&
        std::abs(dens - roomDensity_) < 0.005f &&
        std::abs(hf - roomGainHF_) < 0.01f) {
        return true;
    }
    // Preserve SPR's early -> mid -> late -> cavern band hierarchy around the
    // measured room T60, and commit each updated effect to its auxiliary slot.
    // OpenAL Soft updates same-type slot properties in place without clearing tails.
    constexpr std::array<float, kReverbBands> kDecayMult{0.25f, 0.60f, 1.00f, 1.40f};
    constexpr std::array<float, kReverbBands> kDecayMin{0.10f, 0.12f, 0.15f, 0.20f};
    constexpr std::array<float, kReverbBands> kDecayMax{4.00f, 10.0f, 20.0f, 20.0f};
    constexpr std::array<float, kReverbBands> kDensMult{0.35f, 0.70f, 1.00f, 1.00f};
    for (std::size_t i = 0; i < kReverbBands; ++i) {
        if (reverbs_[i] == 0) continue;
        const float bandDecay = std::clamp(decay * kDecayMult[i], kDecayMin[i], kDecayMax[i]);
        const float bandDens = i == 3
            ? std::clamp(std::max(dens, 0.35f), 0.0f, 1.0f)
            : std::clamp(dens * kDensMult[i], 0.0f, 1.0f);
        const float bandHf = i == 3 ? std::clamp(hf * 0.92f, 0.0f, 1.0f) : hf;
        alEffectf(reverbs_[i], AL_EAXREVERB_DECAY_TIME, bandDecay);
        alEffectf(reverbs_[i], AL_EAXREVERB_DENSITY, bandDens);
        alEffectf(reverbs_[i], AL_EAXREVERB_GAINHF, bandHf);
        if (slots_[i] != 0)
            alAuxiliaryEffectSloti(slots_[i], AL_EFFECTSLOT_EFFECT,
                                   static_cast<ALint>(reverbs_[i]));
    }
    roomDecay_ = decay;
    roomDensity_ = dens;
    roomGainHF_ = hf;
    return alGetError() == AL_NO_ERROR;
}

bool OpenAlSoftEfx::applySilentSends(ALuint source) noexcept {
    if (!ready() || alcGetCurrentContext() != context_ || source == 0) return false;
    while (alGetError() != AL_NO_ERROR) {}
    // Keep the loopback direct path flat/unity while muting every incoming effect
    // send. Do not zero reverb effect gain/decay or echo feedback: those are output
    // controls and would truncate an already-accumulated tail.
    if (directFilter_ != 0) {
        alFilterf(directFilter_, AL_LOWPASS_GAIN, 1.0f);
        alFilterf(directFilter_, AL_LOWPASS_GAINHF, 1.0f);
        alSourcei(source, AL_DIRECT_FILTER, static_cast<ALint>(directFilter_));
    }
    for (std::size_t i = 0; i < sendFilters_.size(); ++i) {
        if (sendFilters_[i] == 0) continue;
        alFilterf(sendFilters_[i], AL_LOWPASS_GAIN, 0.0f);
        alFilterf(sendFilters_[i], AL_LOWPASS_GAINHF, 1.0f);
    }
    if (maxAuxSends_ >= 1 && slots_[0] != 0)
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[0]), 0,
                   static_cast<ALint>(sendFilters_[0]));
    if (maxAuxSends_ >= 2 && echoFilter_ != 0) {
        alFilterf(echoFilter_, AL_LOWPASS_GAIN, 0.0f);
        alFilterf(echoFilter_, AL_LOWPASS_GAINHF, 1.0f);
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(echoSlot_), 1,
                   static_cast<ALint>(echoFilter_));
    }
    if (maxAuxSends_ >= 3 && slots_[1] != 0)
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[1]), 2,
                   static_cast<ALint>(sendFilters_[1]));
    if (maxAuxSends_ >= 4 && slots_[2] != 0)
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[2]), 3,
                   static_cast<ALint>(sendFilters_[2]));
    if (maxAuxSends_ >= 5 && slots_[3] != 0)
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(slots_[3]), 4,
                   static_cast<ALint>(sendFilters_[3]));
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
    roomDecay_ = 0.0f;
    roomDensity_ = 0.0f;
    roomGainHF_ = -1.0f;
    committedEchoDelay_ = -1.0f;
    committedEchoLrDelay_ = -1.0f;
    committedEchoDamping_ = -1.0f;
    committedEchoFeedback_ = -1.0f;
    committedEchoSpread_ = -99.0f;
    g_sharedReverbSlot = 0;
    g_sharedEchoSlot = 0;
    g_sharedEchoFilter = 0;
    slots_.fill(0);
    reverbs_.fill(0);
    sendFilters_.fill(0);
    directFilter_ = 0;
    echo_ = 0;
    echoSlot_ = 0;
    echoFilter_ = 0;
}

} // namespace sprbedrock::audio
