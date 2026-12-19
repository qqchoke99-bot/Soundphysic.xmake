// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "OpenAlSoftEfx.hpp"
#include "spr/AirAbsorption.hpp"
#include "spr/EnvironmentProbe.hpp"

#include <AL/alext.h>
#include <AL/efx.h>
#include <algorithm>
#include <cmath>

namespace sprbedrock::audio {
namespace {
using LoopbackOpenFn = ALCdevice* (*)(const ALCchar*);
using RenderFormatFn = ALCboolean (*)(ALCdevice*, ALCsizei, ALCenum, ALCenum);
using RenderSamplesFn = void (*)(ALCdevice*, ALCvoid*, ALCsizei);

constexpr std::array<float, OpenAlSoftEfx::kReverbBands> kLoopbackSlotGain{
    0.47f, 0.57f, 0.70f, 0.72f};
constexpr std::array<float, OpenAlSoftEfx::kReverbBands> kLoopbackEarlyGain{
    1.18f, 0.52f, 0.20f, 0.08f};
constexpr std::array<float, OpenAlSoftEfx::kReverbBands> kLoopbackLateGain{
    1.78f, 2.26f, 2.96f, 3.20f};
constexpr std::array<float, OpenAlSoftEfx::kReverbBands> kLoopbackDecayHfRatio{
    0.66f, 0.76f, 0.82f, 0.80f};
constexpr std::array<float, OpenAlSoftEfx::kReverbBands> kLoopbackDecayLfRatio{
    1.00f, 1.01f, 1.04f, 1.06f};
// Room modes (Phase 1): DECAY_LFRATIO targets at modeBoost = 1.0. Real small
// hard rooms sustain low frequencies several times longer than the mid-band
// T60 (bathroom-tile boomy bass); the EFX spec caps the ratio at 2.0. Band 0
// (the early cluster) barely moves so tight early reflections stay tight, and
// the boost grows with band length where the tail's body lives.
constexpr std::array<float, OpenAlSoftEfx::kReverbBands> kModeLfRatioTarget{
    1.15f, 1.50f, 1.75f, 1.90f};
// Phase 2 material spectra: how much of the measured diffuse fraction darkens
// each band's static HF gain. Band 0 (early cluster) is exempt so tight early
// reflections keep their voicing; the ladder steepens with band length, where
// scattered late energy actually lives. At diffuseFraction = 1 the cavern band
// loses 55 % of its HF input gain - a gravel cave vs a stone cave.
constexpr std::array<float, OpenAlSoftEfx::kReverbBands> kMaterialDarkWeight{
    0.0f, 0.15f, 0.35f, 0.55f};
constexpr float kLoopbackEchoSlotGain = 0.85f;

float smoothstep01(float edge0, float edge1, float x) noexcept {
    if (!(edge1 > edge0) || !std::isfinite(x)) return x >= edge1 ? 1.0f : 0.0f;
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
}

OpenAlSoftEfx::~OpenAlSoftEfx() { shutdown(); }

bool OpenAlSoftEfx::initializeLoopback(int rate, bool requestHrtf) noexcept {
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
    std::array<ALCint, 12> attributes{};
    std::size_t attributeCount = 0;
    attributes[attributeCount++] = ALC_FORMAT_CHANNELS_SOFT;
    attributes[attributeCount++] = ALC_STEREO_SOFT;
    attributes[attributeCount++] = ALC_FORMAT_TYPE_SOFT;
    attributes[attributeCount++] = ALC_FLOAT_SOFT;
    attributes[attributeCount++] = ALC_FREQUENCY;
    attributes[attributeCount++] = rate;
    attributes[attributeCount++] = ALC_MAX_AUXILIARY_SENDS;
    attributes[attributeCount++] = static_cast<ALCint>(kAuxSends);
    const bool hrtfExtension = requestHrtf &&
        alcIsExtensionPresent(device_, "ALC_SOFT_HRTF") == ALC_TRUE;
    if (hrtfExtension) {
        attributes[attributeCount++] = ALC_HRTF_SOFT;
        attributes[attributeCount++] = ALC_TRUE;
    }
    attributes[attributeCount] = 0;
    context_ = alcCreateContext(device_, attributes.data());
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
    if (hrtfExtension) {
        ALCint hrtfStatus = ALC_HRTF_DISABLED_SOFT;
        alcGetIntegerv(device_, ALC_HRTF_STATUS_SOFT, 1, &hrtfStatus);
        hrtfEnabled_ = hrtfStatus == ALC_HRTF_ENABLED_SOFT ||
                       hrtfStatus == ALC_HRTF_HEADPHONES_DETECTED_SOFT;
    }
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
        // DECAY_HFLIMIT pinned ON deliberately, rather than inheriting the default.
        //
        // This flag clamps the HF decay ratio to 1/(343 * CalcDecayLength(aa, T)), which
        // works out to roughly 199.7/T - so it binds on any band longer than ~1.7 s and
        // is inert on short ones. A static reading of that says "our 0.317 ratio at 12 s
        // is capped to 0.207, so the lever is being suppressed". That reading is wrong,
        // and it was measured: with the limit ON the 12 s tail separates HF from LF by
        // -7.3 dB/s; switching it OFF gives -5.7 dB/s, and raising AIR_ABSORPTION_GAINHF
        // to 0.998 or 1.000 (which raises the cap) also gives -5.7 dB/s. Clamping the
        // ratio steepens the internal HF shelf itself, so a smaller ratio is applied but
        // more separation comes out. Leaving it on is both physically consistent and
        // measurably darker; the regression test asserts exactly this ordering.
        alEffecti(reverbs_[i], AL_EAXREVERB_DECAY_HFLIMIT, AL_TRUE);
        alEffectf(reverbs_[i], AL_EAXREVERB_ROOM_ROLLOFF_FACTOR, p.roomRolloffFactor);
        // OpenAL EFX copies effect properties into the slot on attach; commit each
        // configured SPR reverb band so the slot does not stay on generic defaults.
        if (slots_[i] != 0)
            alAuxiliaryEffectSloti(slots_[i], AL_EFFECTSLOT_EFFECT,
                                   static_cast<ALint>(reverbs_[i]));
    }
    loopbackVoiced_ = false;
    roomDecay_ = 0.0f;
    roomDensity_ = 0.0f;
    roomGainHF_ = -1.0f;
    roomMode_ = -1.0f;
    roomDark_ = -1.0f;
    return alGetError() == AL_NO_ERROR;
}

bool OpenAlSoftEfx::configureLoopbackVoicing(const spr::SoundPhysicsConfig& config) noexcept {
    if (!configureReverbBands(config)) return false;
    while (alGetError() != AL_NO_ERROR) {}
    const auto c = spr::validated(config);
    const float scale = std::clamp(c.reverbGain, 0.1f, 1.35f);
    const float brightness = std::clamp(c.reverbBrightness, 0.2f, 1.6f);
    // Calibrate the 4 parallel EAX reverb bands so late reverberation tails ring out
    // with rich, warm, clearly audible body all the way across multi-second and 30 s
    // decays, while early reflections stay compact and controlled (preventing close
    // transient bloat) and discrete Echo sits clearly noticeable right beneath diffuse
    // cavern reverb.
    for (std::size_t i = 0; i < kReverbBands; ++i) {
        if (reverbs_[i] == 0) continue;
        alEffectf(reverbs_[i], AL_EAXREVERB_GAIN,
                  std::clamp(kLoopbackSlotGain[i] * scale, 0.0f, 1.0f));
        alEffectf(reverbs_[i], AL_EAXREVERB_REFLECTIONS_GAIN, kLoopbackEarlyGain[i]);
        alEffectf(reverbs_[i], AL_EAXREVERB_LATE_REVERB_GAIN, kLoopbackLateGain[i]);
        alEffectf(reverbs_[i], AL_EAXREVERB_DECAY_HFRATIO,
                  std::clamp(kLoopbackDecayHfRatio[i] * brightness,
                             AL_EAXREVERB_MIN_DECAY_HFRATIO,
                             AL_EAXREVERB_MAX_DECAY_HFRATIO));
        alEffectf(reverbs_[i], AL_EAXREVERB_DECAY_LFRATIO,
                  std::clamp(kLoopbackDecayLfRatio[i],
                             AL_EAXREVERB_MIN_DECAY_LFRATIO,
                             AL_EAXREVERB_MAX_DECAY_LFRATIO));
        alEffectf(reverbs_[i], AL_EAXREVERB_DIFFUSION, 1.0f);
        if (slots_[i] != 0) {
            alAuxiliaryEffectSloti(slots_[i], AL_EFFECTSLOT_EFFECT,
                                   static_cast<ALint>(reverbs_[i]));
            alAuxiliaryEffectSlotf(slots_[i], AL_EFFECTSLOT_GAIN, 1.0f);
        }
    }
    loopbackVoiced_ = true;
    if (echoSlot_ != 0) {
        // Slightly elevated Echo slot gain (0.90f vs 0.72f) makes discrete canyon,
        // cliff, gallery, and distant cave-wall echoes immediately easy to notice while
        // keeping diffuse cave reverb comfortably ahead and preserving zero clipping.
        alAuxiliaryEffectSlotf(echoSlot_, AL_EFFECTSLOT_GAIN, kLoopbackEchoSlotGain);
    }
    // Capture each band's late delay, so RT Audio can restore the original voicing.
    for (std::size_t i = 0; i < kReverbBands; ++i) {
        float value = AL_EAXREVERB_DEFAULT_LATE_REVERB_DELAY;
        if (reverbs_[i] != 0) alGetEffectf(reverbs_[i], AL_EAXREVERB_LATE_REVERB_DELAY, &value);
        reflectionBaselineLateDelay_[i] = std::isfinite(value) ? value : AL_EAXREVERB_DEFAULT_LATE_REVERB_DELAY;
    }
    // Record what OpenAL actually holds for the early cluster, so RT Audio can restore
    // it exactly rather than assuming the value it wrote survived intact.
    if (reverbs_[0] != 0) {
        float g = -1.0f, d = -1.0f;
        alGetEffectf(reverbs_[0], AL_EAXREVERB_REFLECTIONS_GAIN, &g);
        alGetEffectf(reverbs_[0], AL_EAXREVERB_REFLECTIONS_DELAY, &d);
        if (std::isfinite(g) && std::isfinite(d)) {
            reflectionBaselineGain_ = g;
            reflectionBaselineDelay_ = d;
        }
        while (alGetError() != AL_NO_ERROR) {}
    }
    return alGetError() == AL_NO_ERROR;
}

// Ray Tracing Audio (beta): drive the EAX early-reflection cluster from a measured
// reflection pattern.
//
// This is the part of Sound Physics Perfected that actually makes traced rays audible.
// Its reverb-seeking rays (RaycastingHelper.castBlueRay) fire from each bounce point
// back at the listener, sort the returns by flight time into early (< 50 ms) and late
// (>= 50 ms), and keep a visibility-weighted strength per group. Those strengths then
// drive the reverb's reflection parameters rather than only its decay.
//
// We do the same with the measurements SPZR already produces: SppRoomMeasurement
// reports early visibility and full early-return path length from three-bounce rays
// with a real return-path visibility test.
//
// Two details matter for this to be audible rather than decorative:
//
//   1. REFLECTIONS_DELAY is what makes the cluster late. OpenAL Soft's early taps are
//      fixed at 0, 1.0, 2.1 and 3.4 ms; ReflectionsDelay shifts all of them, so feeding
//      it the measured early flight time moves the first reflection out to where the
//      wall actually is. Without this the cluster stays at ~0 ms and the change is
//      inaudible no matter how the gain is set.
//   2. REFLECTIONS_GAIN is bounded well below the loopback constants. Early reflections
//      sum with the dry signal, so excessive gain combs (hollow, metallic). The ceiling
//      here is 0.55 against the existing 1.18 on band 0 - deliberately conservative,
//      because "too much early energy" is the failure mode that sounds worse than none.
//
// `enabled == false` restores the exact loopback constants, so the toggle is a true A/B
// rather than a slow drift.
bool OpenAlSoftEfx::applyReflectionShape(bool enabled, float earlyVisibility,
                                         float earlyArrivalMeters, float lateArrivalMeters) noexcept {
    if (!ready() || alcGetCurrentContext() != context_) return false;

    // Restore the pre-feature voicing exactly and skip the AL calls when nothing changed.
    if (!enabled) {
        if (!reflectionShapeOn_ && reflectionGain_ < 0.0f) return true;
        while (alGetError() != AL_NO_ERROR) {}
        // If the baseline was never captured (no usable loopback device), fall back to
        // the documented EFX default rather than pretending the parameter is 0.
        const float baseDelay = (reflectionBaselineDelay_ >= 0.0f)
            ? reflectionBaselineDelay_ : AL_EAXREVERB_DEFAULT_REFLECTIONS_DELAY;
        for (std::size_t i = 0; i < kReverbBands; ++i) {
            if (reverbs_[i] == 0) continue;
            // Band 0 gets the captured pre-feature value; the other bands never held one
            // because the loopback voicing only writes gain per band.
            const float baseGain = (i == 0 && reflectionBaselineGain_ >= 0.0f)
                ? reflectionBaselineGain_ : kLoopbackEarlyGain[i];
            alEffectf(reverbs_[i], AL_EAXREVERB_REFLECTIONS_GAIN, baseGain);
            alEffectf(reverbs_[i], AL_EAXREVERB_REFLECTIONS_DELAY, baseDelay);
            alEffectf(reverbs_[i], AL_EAXREVERB_LATE_REVERB_DELAY, reflectionBaselineLateDelay_[i]);
            if (slots_[i] != 0)
                alAuxiliaryEffectSloti(slots_[i], AL_EFFECTSLOT_EFFECT,
                                       static_cast<ALint>(reverbs_[i]));
        }
        if (alGetError() != AL_NO_ERROR) return false;
        reflectionShapeOn_ = false;
        reflectionGain_ = -1.0f;
        reflectionDelay_ = -1.0f;
        reflectionLateDelay_ = -1.0f;
        return alGetError() == AL_NO_ERROR;
    }

    const float visibility =
        std::isfinite(earlyVisibility) ? std::clamp(earlyVisibility, 0.0f, 1.0f) : 0.0f;
    const float metres = std::isfinite(earlyArrivalMeters)
        ? std::clamp(earlyArrivalMeters, 0.0f, 120.0f) : 0.0f;

    // Flight time for the mean early path at 343 m/s, then the first reflection is that
    // far behind the source. Capped at ReverbMaxReflectionsDelay territory (OpenAL clamps
    // to AL_EAXREVERB_MAX_REFLECTIONS_DELAY = 0.3 s; 120 m is ~0.35 s so clamp first).
    const float delay = std::clamp(metres / 343.0f, 0.0f,
                                   AL_EAXREVERB_MAX_REFLECTIONS_DELAY);

    // No visible early returns means no early cluster: collapse the reflections to
    // near-silence instead of leaving a stale bright cluster from the previous room.
    const float band0Gain = 0.55f * visibility;
    // EAX late delay is relative to reflections delay. Only use a measured
    // visible late arrival; otherwise keep the original per-band late delay.
    const bool hasLate = std::isfinite(lateArrivalMeters) && lateArrivalMeters >= 17.15f;
    const float lateDelay = hasLate
        ? std::clamp(lateArrivalMeters / 343.0f - delay,
                     AL_EAXREVERB_MIN_LATE_REVERB_DELAY, AL_EAXREVERB_MAX_LATE_REVERB_DELAY)
        : -1.0f;

    if (reflectionShapeOn_ &&
        std::abs(band0Gain - reflectionGain_) < 0.005f &&
        std::abs(delay - reflectionDelay_) < 0.002f &&
        std::abs(lateDelay - reflectionLateDelay_) < 0.002f) {
        return true;
    }

    while (alGetError() != AL_NO_ERROR) {}
    for (std::size_t i = 0; i < kReverbBands; ++i) {
        if (reverbs_[i] == 0) continue;
        // Keep the measured cluster's relative band balance (later bands carry the
        // longer, dimmer part of it) but scale it by visibility.
        alEffectf(reverbs_[i], AL_EAXREVERB_REFLECTIONS_GAIN,
                  std::clamp(kLoopbackEarlyGain[i] * (band0Gain / 1.18f), 0.0f,
                             AL_EAXREVERB_MAX_REFLECTIONS_GAIN));
        alEffectf(reverbs_[i], AL_EAXREVERB_REFLECTIONS_DELAY, delay);
        alEffectf(reverbs_[i], AL_EAXREVERB_LATE_REVERB_DELAY,
                  hasLate ? lateDelay : reflectionBaselineLateDelay_[i]);
        // EFX slots use a copy of effect properties. Updating the effect object
        // alone does not reliably update the reverb that is actually heard.
        if (slots_[i] != 0)
            alAuxiliaryEffectSloti(slots_[i], AL_EFFECTSLOT_EFFECT,
                                   static_cast<ALint>(reverbs_[i]));
    }
    if (alGetError() != AL_NO_ERROR) return false;
    reflectionShapeOn_ = true;
    reflectionGain_ = band0Gain;
    reflectionDelay_ = delay;
    reflectionLateDelay_ = lateDelay;
    return alGetError() == AL_NO_ERROR;
}

// Ray Tracing Audio (beta) port chamber.
//
// The four listener reverb bands answer "what does my own room sound like". This answers
// a different question: when sound leaves a chamber through a doorway, corridor or cave
// mouth and comes back from the space beyond, when does that return arrive and how loud
// is it. The geometry is per-source (measured from the source, not the listener), so it
// lives on its own effect and slot fed by send 5 rather than being folded into the
// listener bands.
//
// EAX reverb is used purely as a delay mechanism: only the early-reflection cluster is
// audible (late-reverb gain is zero). `REFLECTIONS_DELAY` shifts OpenAL Soft's four
// fixed early taps, so the audible result is a return cluster arriving at the measured
// flight time instead of at zero. It does not synthesise one discrete tap per wall -
// EFX cannot express that - but it does make the return start when the sound would
// actually get back, which is the moving-through-a-doorway cue.
//
// enabled=false leaves the send gain at zero, so this is fully inert when RT Audio is off
// and the mix stays bit-identical to the pre-feature build.
bool OpenAlSoftEfx::applyPortChamber(bool enabled, float portDistanceMetres,
                                     float visibility) noexcept {
    if (!ready() || alcGetCurrentContext() != context_) return false;
    if (port_ == 0 || portSlot_ == 0 || portFilter_ == 0) return false;

    if (!enabled) {
        if (!portChamberOn_ && portChamberGain_ <= 0.0f) return true;
        portChamberOn_ = false;
        portChamberGain_ = 0.0f;
        portDistance_ = -1.0f;
        portVisibility_ = -1.0f;
        return true;
    }

    const float metres = std::isfinite(portDistanceMetres)
        ? std::clamp(portDistanceMetres, 0.0f, 200.0f) : 0.0f;
    const float vis = std::isfinite(visibility) ? std::clamp(visibility, 0.0f, 1.0f) : 0.0f;
    // A port that returns essentially instantly is the listener's own room, which the
    // four bands already voice. Requiring a real travel distance keeps this from
    // double-voicing the space the listener is standing in.
    const bool hasPort = metres >= 3.0f && vis > 1.0e-3f;
    const float delay = std::clamp(metres / 343.0f, 0.0f,
                                   AL_EAXREVERB_MAX_REFLECTIONS_DELAY);
    // Keep the port return clearly below the direct sound and beneath the reverb the
    // listener's own room produces; it is a cue, not a second room.
    const float gain = hasPort ? std::clamp(0.30f * vis, 0.0f, 0.30f) : 0.0f;
    // Phase 2 aperture/portal model: sound crossing to the connected space
    // loses treble to ISO 9613-1 air absorption over the measured port
    // distance (6 kHz band), so a far cavern beyond the doorway arrives
    // darker than an adjacent room. Derived from `metres`, so the delay
    // change-detection below already covers it.
    const float hf = spr::isoPathGainHf(hasPort ? metres : 0.0f);

    if (portChamberOn_ && std::abs(delay - portDistance_) < 0.002f &&
        std::abs(gain - portVisibility_) < 0.005f) {
        return true;
    }

    while (alGetError() != AL_NO_ERROR) {}
    alEffectf(port_, AL_EAXREVERB_REFLECTIONS_DELAY, delay);
    alEffectf(port_, AL_EAXREVERB_REFLECTIONS_GAIN, gain);
    alEffectf(port_, AL_EAXREVERB_GAINHF, hf);
    alAuxiliaryEffectSloti(portSlot_, AL_EFFECTSLOT_EFFECT, static_cast<ALint>(port_));
    portChamberOn_ = hasPort;
    portDistance_ = delay;
    portVisibility_ = gain;
    portChamberGain_ = hasPort ? vis : 0.0f;
    return alGetError() == AL_NO_ERROR;
}

// Echo parameters live on the effect; the send gain rides on a dedicated filter so
// the dry path is never touched.
void OpenAlSoftEfx::alsource_setEcho(ALuint source, const spr::AcousticResult& e) noexcept {
    const float sendGain =
        std::isfinite(e.echoSendGain) ? std::clamp(e.echoSendGain, 0.0f, 1.0f) : 0.0f;
    const float sendHf = std::isfinite(e.sendCutoff[1])
        ? std::clamp(0.20f + 0.80f * std::clamp(e.sendCutoff[1], 0.0f, 1.0f), 0.30f, 1.0f)
        : 1.0f;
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
    // RT Audio port chamber (send 5). Fed by the measured connected-space reflections,
    // scaled by the same send gain as reverb band 0 so it tracks audibility rather than
    // adding a fixed wash.
    if (sends >= 6 && portSlot_ != 0 && portChamberOn_) {
        const float portGain = std::clamp(e.sendGain[0] * portChamberGain_, 0.0f, 1.0f);
        alFilterf(portFilter_, AL_LOWPASS_GAIN, portGain);
        alFilterf(portFilter_, AL_LOWPASS_GAINHF, 1.0f);
        alSource3i(source, AL_AUXILIARY_SEND_FILTER, static_cast<ALint>(portSlot_),
                   static_cast<ALint>(kPortSend), static_cast<ALint>(portFilter_));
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
                                     float gainHF, float modeBoost,
                                     float materialDarkening) noexcept {
    if (!ready() || alcGetCurrentContext() != context_) return false;
    if (!std::isfinite(decaySeconds) || !(decaySeconds > 0.0f)) return false;
    while (alGetError() != AL_NO_ERROR) {}
    const float decay = std::clamp(decaySeconds, AL_EAXREVERB_MIN_DECAY_TIME,
                                   std::min(spr::kMaxReverbDecaySeconds,
                                            AL_EAXREVERB_MAX_DECAY_TIME));
    const float dens = std::isfinite(density) ? std::clamp(density, 0.0f, 1.0f) : 0.0f;
    const float hf = std::isfinite(gainHF) ? std::clamp(gainHF, 0.0f, 1.0f) : 1.0f;
    // Room-mode strength: 0 restores the baseline LF decay ratios exactly.
    const float mode = std::isfinite(modeBoost) ? std::clamp(modeBoost, 0.0f, 1.0f)
                                               : 0.0f;
    // Measured diffuse fraction: 0 restores the baseline per-band HF gains.
    const float dark = std::isfinite(materialDarkening)
        ? std::clamp(materialDarkening, 0.0f, 1.0f) : 0.0f;
    if (std::abs(decay - roomDecay_) < 0.01f &&
        std::abs(dens - roomDensity_) < 0.005f &&
        std::abs(hf - roomGainHF_) < 0.01f &&
        std::abs(mode - roomMode_) < 0.02f &&
        std::abs(dark - roomDark_) < 0.02f) {
        return true;
    }
    // Preserve SPR's early -> mid -> late -> cavern band hierarchy around the
    // measured room T60 all the way up to 30.0 s, and commit each updated effect to
    // its auxiliary slot. In loopback mode, gently lift LATE_REVERB_GAIN on long
    // multi-second bands to offset OpenAL Soft's 1/sqrt(T60) DensityGain attenuation
    // so 10..30 s decay tails remain clearly audible instead of starting too quiet.
    constexpr std::array<float, kReverbBands> kDecayMult{
        spr::kBandDecayMult[0], spr::kBandDecayMult[1],
        spr::kBandDecayMult[2], spr::kBandDecayMult[3]};
    constexpr std::array<float, kReverbBands> kDecayMin{0.10f, 0.12f, 0.15f, 0.20f};
    constexpr std::array<float, kReverbBands> kDecayMax{6.00f, 15.0f, 30.0f, 30.0f};
    constexpr std::array<float, kReverbBands> kDensMult{0.35f, 0.70f, 1.00f, 1.00f};
    for (std::size_t i = 0; i < kReverbBands; ++i) {
        if (reverbs_[i] == 0) continue;
        const float maxBand = std::min(kDecayMax[i], AL_EAXREVERB_MAX_DECAY_TIME);
        const float bandDecay = std::clamp(decay * kDecayMult[i], kDecayMin[i], maxBand);
        const float bandDens = i == 3
            ? std::clamp(std::max(dens, 0.38f), 0.0f, 1.0f)
            : std::clamp(dens * kDensMult[i], 0.0f, 1.0f);
        const float bandHf = i == 3 ? std::clamp(hf * 0.94f, 0.0f, 1.0f) : hf;
        // Decay-dependent HF damping: this is how a cave actually darkens.
        //
        // High frequencies decay faster than low ones in a real room, so a long tail
        // settles into lows on its own - bright attack, warm body - without any filter
        // placed before the reverb. AL_EAXREVERB_DECAY_HFRATIO is exactly that control
        // (HF decay time = decayTime * ratio), and it is measured working here: at a
        // fixed 6 s decay, lowering the ratio from 1.00 to 0.35 took the HF slope from
        // -9.0 to -12.4 dB/s while LF moved only -7.8 to -6.3, i.e. HF-LF separation
        // went from -1.2 to -6.1 dB. An earlier note in this file claimed the parameter
        // was dead; that was a measurement error (the wrong window was being compared),
        // not a limitation of OpenAL.
        //
        // The ratio is tied to decay depth, so a 1 s house keeps a nearly flat HF decay
        // and a 10 s cavern gets a much steeper one. That is the difference between "the
        // cave is darker" and "a lowpass was applied to the reverb input".
        const float caveDepth = smoothstep01(1.2f, 9.0f, decay);
        const float hfRatioScale = 1.0f - 0.55f * caveDepth;
        const float bandHfRatio = std::clamp(
            std::clamp(kLoopbackDecayHfRatio[i] * hfRatioScale,
                       AL_EAXREVERB_MIN_DECAY_HFRATIO, AL_EAXREVERB_MAX_DECAY_HFRATIO)
                * std::clamp(hf, 0.35f, 1.0f),
            AL_EAXREVERB_MIN_DECAY_HFRATIO, AL_EAXREVERB_MAX_DECAY_HFRATIO);
        alEffectf(reverbs_[i], AL_EAXREVERB_DECAY_TIME, bandDecay);
        alEffectf(reverbs_[i], AL_EAXREVERB_DENSITY, bandDens);
        // Phase 2 material spectra: rough (diffuse-measured) rooms lose more
        // HF per bounce, so the late bands' input HF gain darkens by the
        // measured diffuse fraction while band 0 stays untouched. dark = 0
        // writes exactly the pre-feature bandHf.
        alEffectf(reverbs_[i], AL_EAXREVERB_GAINHF,
                  std::clamp(bandHf * (1.0f - dark * kMaterialDarkWeight[i]),
                             0.0f, 1.0f));
        alEffectf(reverbs_[i], AL_EAXREVERB_DECAY_HFRATIO, bandHfRatio);
        // Room modes (Phase 1): scale the LF decay ratio from the loopback
        // baseline toward the small-room target by the published mode strength.
        // mode 0 lands exactly on kLoopbackDecayLfRatio[i] (shipped voicing).
        const float lfRatio = std::clamp(
            kLoopbackDecayLfRatio[i] +
                mode * (kModeLfRatioTarget[i] - kLoopbackDecayLfRatio[i]),
            AL_EAXREVERB_MIN_DECAY_LFRATIO, AL_EAXREVERB_MAX_DECAY_LFRATIO);
        alEffectf(reverbs_[i], AL_EAXREVERB_DECAY_LFRATIO, lfRatio);
        if (loopbackVoiced_ && i >= 1) {
            const float longTailLift =
                1.0f + 0.34f * smoothstep01(4.5f, 30.0f, bandDecay);
            const float lateGain = std::clamp(
                kLoopbackLateGain[i] * longTailLift,
                AL_EAXREVERB_MIN_LATE_REVERB_GAIN,
                AL_EAXREVERB_MAX_LATE_REVERB_GAIN);
            alEffectf(reverbs_[i], AL_EAXREVERB_LATE_REVERB_GAIN, lateGain);
        }
        if (slots_[i] != 0)
            alAuxiliaryEffectSloti(slots_[i], AL_EFFECTSLOT_EFFECT,
                                   static_cast<ALint>(reverbs_[i]));
    }
    roomDecay_ = decay;
    roomDensity_ = dens;
    roomGainHF_ = hf;
    roomMode_ = mode;
    roomDark_ = dark;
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
    alGenEffects(1, &port_);
    alGenAuxiliaryEffectSlots(1, &portSlot_);
    alGenFilters(1, &portFilter_);
    if (alGetError() != AL_NO_ERROR || !reverbs_[0] || !slots_[0] ||
        !directFilter_ || !sendFilters_[0] || !echo_ || !echoSlot_ || !echoFilter_)
        return false;
    alEffecti(echo_, AL_EFFECT_TYPE, AL_EFFECT_ECHO);
    alAuxiliaryEffectSloti(echoSlot_, AL_EFFECTSLOT_EFFECT, static_cast<ALint>(echo_));
    alAuxiliaryEffectSloti(echoSlot_, AL_EFFECTSLOT_AUXILIARY_SEND_AUTO, AL_TRUE);
    alFilteri(echoFilter_, AL_FILTER_TYPE, AL_FILTER_LOWPASS);

    // Port chamber. EAX reverb (not Echo) on purpose: an Echo tap is capped at
    // AL_ECHO_MAX_DELAY = 0.207 s, which cannot express a reflection that leaves a
    // chamber and returns from an adjacent one at a realistic distance. Only the
    // early-reflection cluster is used; the late tail is muted so this adds arrival
    // geometry without adding a second reverb wash.
    if (port_ != 0 && portSlot_ != 0 && portFilter_ != 0) {
        alEffecti(port_, AL_EFFECT_TYPE, AL_EFFECT_EAXREVERB);
        alEffectf(port_, AL_EAXREVERB_REFLECTIONS_GAIN, 0.0f);
        alEffectf(port_, AL_EAXREVERB_REFLECTIONS_DELAY, 0.0f);
        alEffectf(port_, AL_EAXREVERB_LATE_REVERB_GAIN, 0.0f);
        alEffectf(port_, AL_EAXREVERB_DECAY_TIME, 0.20f);
        alEffectf(port_, AL_EAXREVERB_DIFFUSION, 1.0f);
        alEffectf(port_, AL_EAXREVERB_GAIN, 1.0f);
        alEffectf(port_, AL_EAXREVERB_GAINHF, 0.60f);
        alEffectf(port_, AL_EAXREVERB_AIR_ABSORPTION_GAINHF, 0.990f);
        alAuxiliaryEffectSloti(portSlot_, AL_EFFECTSLOT_EFFECT, static_cast<ALint>(port_));
        alAuxiliaryEffectSloti(portSlot_, AL_EFFECTSLOT_AUXILIARY_SEND_AUTO, AL_TRUE);
        alFilteri(portFilter_, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
    }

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
    loopbackVoiced_ = false;
    hrtfEnabled_ = false;
    roomDecay_ = 0.0f;
    roomDensity_ = 0.0f;
    roomGainHF_ = -1.0f;
    roomMode_ = -1.0f;
    roomDark_ = -1.0f;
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
