#pragma once

#include <AL/al.h>
#include <AL/alc.h>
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

    // Longest band decay relative to the measured room T60.
    //
    // The four bands ring at 0.25x, 0.60x, 1.00x and 1.35x the room T60 (see the
    // kDecayMult table in applyReverbShape). T60 is by definition the time to fall 60 dB,
    // i.e. to inaudibility, so the SLOWEST band - not the room T60 - defines when a tail is
    // actually finished. Anything that schedules a release must wait for this multiple, or
    // it truncates a tail that still has audible energy in it (at 1.15x the cavern band is
    // still at -51 dB).
    static constexpr float kLongestBandDecayMult = 1.35f;
    // Auxiliary send layout: 0 = reverb band 0, 1 = dedicated Echo, 2 = reverb
    // band 1, 3 = reverb band 2, 4 = reverb band 3 (falls back to combined 2/3 on
    // send 3 if a device grants only 4 sends). OpenAL Soft supports up to 6 sends.
    static constexpr std::size_t kEchoSlot = 1;
    static constexpr std::size_t kAuxSends = 5;

    OpenAlSoftEfx() = default;
    ~OpenAlSoftEfx();
    OpenAlSoftEfx(const OpenAlSoftEfx&) = delete;
    OpenAlSoftEfx& operator=(const OpenAlSoftEfx&) = delete;

    // Preferred full-OpenAL path: open the Android default output device. A
    // requested rate of 0 means let the device choose, then query the real rate.
    bool initializePhysical(const char* deviceName = nullptr, int requestedRate = 0) noexcept;
    // Hybrid-only path: use the actual FMOD software rate for loopback rendering.
    bool initializeLoopback(int negotiatedFmodRate) noexcept;
    void shutdown() noexcept;
    float roomDecay() const noexcept { return roomDecay_; }
    float roomDensity() const noexcept { return roomDensity_; }
    bool ready() const noexcept { return device_ != nullptr && context_ != nullptr; }
    bool isLoopback() const noexcept { return loopback_; }
    int outputRate() const noexcept { return outputRate_; }
    int maxAuxiliarySends() const noexcept { return maxAuxSends_; }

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
    bool applyReverbShape(float decaySeconds, float density, float gainHF) noexcept;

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
    std::array<ALuint, kReverbBands> slots_{};
    std::array<ALuint, kReverbBands> reverbs_{};
    ALuint directFilter_ = 0;
    ALuint echo_ = 0;
    ALuint echoSlot_ = 0;
    // Last room shape written, for diagnostics and redundant-reload suppression.
    float roomDecay_ = 0.0f;
    float roomDensity_ = 0.0f;
    float roomGainHF_ = -1.0f;
    float committedEchoDelay_ = -1.0f;
    float committedEchoLrDelay_ = -1.0f;
    float committedEchoDamping_ = -1.0f;
    float committedEchoFeedback_ = -1.0f;
    float committedEchoSpread_ = -99.0f;
    ALuint echoFilter_ = 0;
    std::array<ALuint, kReverbBands> sendFilters_{};
    float reverbSendGain_ = -1.0f;
    float echoSendGain_ = -1.0f;
};

} // namespace sprbedrock::audio
