// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/efx.h>
#include "spr/AcousticEvaluator.hpp"
#include "spr/ReverbBands.hpp"
#include <array>
#include <cstddef>

namespace sprbedrock::audio {

// Owns a genuine OpenAL Soft context and EFX resources. Physical Android
// output is the preferred mode; loopback is retained for a PCM bridge fallback.
class OpenAlSoftEfx final {
public:
    static constexpr std::size_t kReverbBands = 4;

    // Auxiliary send layout: 0 = reverb band 0, 1 = dedicated Echo, 2 = reverb
    // band 1, 3 = reverb band 2, 4 = reverb band 3 (falls back to combined 2/3 on
    // send 3 if a device grants only 4 sends), 5 = RT Audio port chamber.
    //
    // OpenAL Soft hard-caps sends at MaxSendCount = 6 (core/voice.h), so 6 is the
    // ceiling - there is no spare send beyond this one. Effect *slots* are not so
    // limited (AuxiliaryEffectSlotMax = 64), so extra effects are cheap to add as
    // long as each one gets one of the six sends.
    static constexpr std::size_t kEchoSlot = 1;
    static constexpr std::size_t kPortSend = 5;
    static constexpr std::size_t kAuxSends = 6;

    OpenAlSoftEfx() = default;
    ~OpenAlSoftEfx();
    OpenAlSoftEfx(const OpenAlSoftEfx&) = delete;
    OpenAlSoftEfx& operator=(const OpenAlSoftEfx&) = delete;

    // Preferred full-OpenAL path: open the Android default output device. A
    // requested rate of 0 means let the device choose, then query the real rate.
    bool initializePhysical(const char* deviceName = nullptr, int requestedRate = 0) noexcept;
    // Hybrid-only path: use the actual FMOD software rate for loopback rendering.
    // HRTF may be requested for the per-source renderer; callers must still query
    // hrtfEnabled() and keep the FMOD dry path intact when the device refuses it.
    bool initializeLoopback(int negotiatedFmodRate, bool requestHrtf = false) noexcept;
    void shutdown() noexcept;
    float roomDecay() const noexcept { return roomDecay_; }
    float roomDensity() const noexcept { return roomDensity_; }
    bool ready() const noexcept { return device_ != nullptr && context_ != nullptr; }
    bool isLoopback() const noexcept { return loopback_; }
    int outputRate() const noexcept { return outputRate_; }
    int maxAuxiliarySends() const noexcept { return maxAuxSends_; }
    bool hrtfEnabled() const noexcept { return hrtfEnabled_; }

    // Call from the thread that owns the OpenAL context; restore the returned
    // prior context before leaving the worker if it was not null.
    ALCcontext* makeCurrent() noexcept;
    void restoreCurrent(ALCcontext* previous) noexcept;
    bool configureReverbBands(const spr::SoundPhysicsConfig& config) noexcept;
    // Applies balanced pure-wet-bus voicing for the FMOD additive loopback bridge:
    // raises diffuse EAX reverb presence across all 4 bands so room/cave space reads
    // clearly over unattenuated dry FMOD audio, and trims the dual-tap Echo slot so
    // discrete repeats sit naturally beneath the reverb tail without clipping.
    bool configureLoopbackVoicing(const spr::SoundPhysicsConfig& config) noexcept;
    bool applySource(ALuint source, const spr::AcousticResult& environment) noexcept;

    // Ray Tracing Audio (beta): map a measured reflection pattern onto the EAX reverb's
    // early-reflection controls, the way Sound Physics Perfected drives them from its
    // reverb-seeking rays. `earlyVisibility` is the fraction of sub-50 ms returns that
    // reach the listener; `earlyArrivalMeters` is the mean path length of those returns.
    //
    // `ReflectionsDelay` shifts OpenAL Soft's four fixed early taps (0, 1.0, 2.1 and
    // 3.4 ms in alc/effects/reverb.cpp), so this moves the whole cluster later in time
    // by the measured flight time instead of leaving it at ~0 ms. That delayed cluster
    // is the audible difference: reverb starts when the first reflection arrives rather
    // than the instant the sound does.
    //
    // Disabled state restores the loopback voicing constants exactly, so turning the
    // toggle off leaves the mix bit-identical to before this feature existed.
    bool applyReflectionShape(bool enabled, float earlyVisibility,
                              float earlyArrivalMeters, float lateArrivalMeters = 0.0f) noexcept;
    // Whether the reflection cluster is currently driven by measurement rather than by
    // the loopback constants. Diagnostic.
    bool reflectionShapeActive() const noexcept { return reflectionShapeOn_; }

    // Connects the loopback source to the effect slots. This is the step that makes a
    // slot audible at all: OpenAL only computes a wet send for a slot the source is
    // actually connected to (alc/alu.cpp: `if(sendslots[i])`). Without it the source
    // plays dry into the render and every effect stays silent - which is exactly what
    // "echo but no reverb" looked like on device.
    bool wireLoopbackSource(ALuint source, float reverbGain, float echoGain) noexcept;

    // Applies one set of acoustics to the loopback source: reverb band gain, echo
    // delay/feedback and the direct-path filter. Returns false on an OpenAL error.
    // Forces every auxiliary send to zero. Used when no measurement exists: the
    // sends must never be left at their defaults, because a default send is a
    // non-zero send and that is audible as uncontrolled reverb and echo.
    // Shapes the room itself: decay time and density for every band. Separate from the
    // per-source sends because a room is a property of the space, not of a sound.
    // `modeBoost` (0..1, default 0 = shipped voicing exactly) scales each band's
    // DECAY_LFRATIO toward the small-room mode targets in spr/RoomModes.hpp, so
    // bass sustains longer than the broadband T60 in small hard enclosures.
    // `materialDarkening` (0..1, default 0 = shipped voicing exactly) is the
    // measured diffuse fraction of the room's bounce surfaces: rough walls
    // scatter more energy per bounce, so late reverb bands darken progressively
    // while band 0 (the early cluster) keeps its voicing.
    bool applyReverbShape(float decaySeconds, float density, float gainHF,
                          float modeBoost = 0.0f,
                          float materialDarkening = 0.0f) noexcept;

    bool applySilentSends(ALuint source) noexcept;

    bool applyLoopbackAcoustics(ALuint source, const spr::AcousticResult& e, float wet) noexcept;

    // Sets the echo send level from a measurement. Zero means "no reflection path
    // returned to the listener", and at zero the echo must be inaudible: a fixed
    // send here is what made the echo audible outdoors.
    bool setEchoSendGain(ALuint source, float gain) noexcept;

    // Handles the per-source renderer needs. This object owns the effects; the
    // renderer only borrows the slots, and only on the worker thread.
    static ALuint sharedReverbSlot() noexcept;
    static ALuint sharedEchoSlot() noexcept;
    static ALuint sharedEchoFilter() noexcept;

    struct SendWiring {
        int auxiliarySends = 0;
        int echoSendIndex = -1;
        int reverbSendIndex = -1;
        float echoSendGain = -1.0f;
        float reverbSendGain = -1.0f;
        bool echoSlotValid = false;
        bool reverbSlotValid = false;
        ALenum lastError = AL_NO_ERROR;
    };
    SendWiring inspectWiring(ALuint source) noexcept;
    ALCdevice* device() const noexcept { return device_; }
    ALCcontext* context() const noexcept { return context_; }

    const std::array<ALuint, kReverbBands>& slots() const noexcept { return slots_; }
    const std::array<ALuint, kReverbBands>& reverbs() const noexcept { return reverbs_; }
    ALuint directFilter() const noexcept { return directFilter_; }
    ALuint echoEffect() const noexcept { return echo_; }
    ALuint echoSlot() const noexcept { return echoSlot_; }
    ALuint echoFilter() const noexcept { return echoFilter_; }
    ALuint portSlot() const noexcept { return portSlot_; }
    ALuint portFilter() const noexcept { return portFilter_; }
    // Distance, in metres, that measured reflections travelled into the connected space.
    // Zero means no connected space was found, which silences the port chamber.
    bool applyPortChamber(bool enabled, float portDistanceMetres,
                          float visibility) noexcept;
    bool portChamberActive() const noexcept { return portChamberOn_; }
    const std::array<ALuint, kReverbBands>& sendFilters() const noexcept { return sendFilters_; }

private:
    bool createEfxResources() noexcept;
    void alsource_setEcho(ALuint source, const spr::AcousticResult& e) noexcept;
    void destroyEfxResources() noexcept;

    ALCdevice* device_ = nullptr;
    ALCcontext* context_ = nullptr;
    int maxAuxSends_ = 0;
    int outputRate_ = 0;
    bool loopback_ = false;
    bool loopbackVoiced_ = false;
    bool hrtfEnabled_ = false;
    std::array<ALuint, kReverbBands> slots_{};
    std::array<ALuint, kReverbBands> reverbs_{};
    ALuint directFilter_ = 0;
    ALuint echo_ = 0;
    ALuint echoSlot_ = 0;
    // Last room shape written, for diagnostics and redundant-reload suppression.
    float roomDecay_ = 0.0f;
    float roomDensity_ = 0.0f;
    float roomGainHF_ = -1.0f;
    // -1 forces the first applyReverbShape to rewrite DECAY_LFRATIO even at mode 0,
    // because configureLoopbackVoicing re-pins the baseline ratios on reconfigure.
    float roomMode_ = -1.0f;
    // Same force-rewrite semantics for the material-spectrum HF ladder.
    float roomDark_ = -1.0f;
    float committedEchoDelay_ = -1.0f;
    float committedEchoLrDelay_ = -1.0f;
    float committedEchoDamping_ = -1.0f;
    float committedEchoFeedback_ = -1.0f;
    float committedEchoSpread_ = -99.0f;
    ALuint echoFilter_ = 0;
    // RT Audio port chamber: reflections that leave the sounding space and travel into a
    // connected one. Separate effect + slot from the four listener reverb bands, because
    // its arrival time is per-source geometry, not the listener's room.
    ALuint port_ = 0;
    ALuint portSlot_ = 0;
    ALuint portFilter_ = 0;
    bool portChamberOn_ = false;
    float portDistance_ = -1.0f;
    float portVisibility_ = -1.0f;
    float portChamberGain_ = 0.0f;
    std::array<ALuint, kReverbBands> sendFilters_{};
    float reverbSendGain_ = -1.0f;
    float echoSendGain_ = -1.0f;
    // Last ray-traced reflection shape written, for redundant-update suppression.
    bool reflectionShapeOn_ = false;
    float reflectionGain_ = -1.0f;
    float reflectionDelay_ = -1.0f;
    float reflectionLateDelay_ = -1.0f;
    std::array<float, kReverbBands> reflectionBaselineLateDelay_{
        AL_EAXREVERB_DEFAULT_LATE_REVERB_DELAY, AL_EAXREVERB_DEFAULT_LATE_REVERB_DELAY,
        AL_EAXREVERB_DEFAULT_LATE_REVERB_DELAY, AL_EAXREVERB_DEFAULT_LATE_REVERB_DELAY};
    // Exact pre-feature band-0 values, read back from OpenAL after the loopback voicing is
    // written. Restoring these rather than an assumed constant is what makes "off" a true
    // A/B: OpenAL Soft does not keep 0.007f as a readable value, so a guessed restore
    // value silently shifts the early cluster.
    float reflectionBaselineGain_ = -1.0f;
    float reflectionBaselineDelay_ = -1.0f;
};

} // namespace sprbedrock::audio
