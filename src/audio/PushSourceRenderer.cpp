// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "PushSourceRenderer.hpp"

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>
#include <AL/efx.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "OpenAlSoftEfx.hpp"
#include "spzr/Log.hpp"

namespace sprbedrock::audio {
namespace {

// Lock-free bounded multi-producer / single-consumer ring (Vyukov sequence slots).
// Safe when FMOD invokes per-channel tap readCallbacks concurrently across mixer
// worker threads; zero locks, zero heap allocation, wait-free single consumer.
struct BatchRing {
    static_assert((PushSourceRenderer::kBatchSlots &
                   (PushSourceRenderer::kBatchSlots - 1)) == 0,
                  "kBatchSlots must be a power of two");
    static constexpr std::size_t kMask = PushSourceRenderer::kBatchSlots - 1;

    struct Cell {
        std::atomic<std::size_t> seq{0};
        PushSourceRenderer::Block block{};
    };

    std::array<Cell, PushSourceRenderer::kBatchSlots> cells{};
    std::atomic<std::size_t> write{0};
    std::atomic<std::size_t> read{0};

    BatchRing() noexcept { reset(); }

    PushSourceRenderer::Block* tryAcquireProducer(std::size_t& outPos) noexcept {
        std::size_t pos = write.load(std::memory_order_relaxed);
        for (;;) {
            Cell& cell = cells[pos & kMask];
            const std::size_t seq = cell.seq.load(std::memory_order_acquire);
            const auto diff =
                static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(pos);
            if (diff == 0) {
                if (write.compare_exchange_weak(pos, pos + 1,
                                                std::memory_order_relaxed,
                                                std::memory_order_relaxed)) {
                    outPos = pos;
                    return &cell.block;
                }
            } else if (diff < 0) {
                return nullptr;  // ring full
            } else {
                pos = write.load(std::memory_order_relaxed);
            }
        }
    }
    void publish(std::size_t pos) noexcept {
        cells[pos & kMask].seq.store(pos + 1, std::memory_order_release);
    }
    PushSourceRenderer::Block* consumer() noexcept {
        const std::size_t r = read.load(std::memory_order_relaxed);
        Cell& cell = cells[r & kMask];
        const std::size_t seq = cell.seq.load(std::memory_order_acquire);
        if (seq != r + 1) return nullptr;
        return &cell.block;
    }
    void release() noexcept {
        const std::size_t r = read.load(std::memory_order_relaxed);
        cells[r & kMask].seq.store(r + PushSourceRenderer::kBatchSlots,
                                   std::memory_order_release);
        read.store(r + 1, std::memory_order_relaxed);
    }
    void reset() noexcept {
        for (std::size_t i = 0; i < PushSourceRenderer::kBatchSlots; ++i) {
            cells[i].seq.store(i, std::memory_order_relaxed);
        }
        write.store(0, std::memory_order_relaxed);
        read.store(0, std::memory_order_release);
    }
};

// Worker owns all OpenAL handles; game/worker share acoustics/retired under g_mapMutex.
struct SourceSlot {
    std::uint32_t channelId = 0;
    ALuint source = 0;
    ALuint reverbFilter = 0;
    ALuint echoFilter = 0;
    ALuint earlyFilter = 0, earlyEffect = 0, earlySlot = 0;
    bool earlyUnavailable = false;
    float earlyDelay = -1.0f;
    // Values last pushed to OpenAL for this voice. Sends only change at the game
    // thread's acoustic cadence (20 Hz), while the loopback renders ~45 blocks a
    // second, so re-sending an identical gain re-takes the context lock and re-runs
    // the parameter validation for nothing. NaN marks "never applied".
    float appliedRevGain = std::numeric_limits<float>::quiet_NaN();
    float appliedRevHf = std::numeric_limits<float>::quiet_NaN();
    float appliedEchoGain = std::numeric_limits<float>::quiet_NaN();
    float appliedEchoHf = std::numeric_limits<float>::quiet_NaN();
    float appliedEarlyGain = std::numeric_limits<float>::quiet_NaN();
    float appliedEarlyHf = std::numeric_limits<float>::quiet_NaN();
    ALuint appliedRevSlot = 0;
    ALuint appliedEchoSlot = 0;
    ALuint appliedEarlySlot = 0;
    bool inUse = false;
    bool born = false;
    std::uint64_t lastSeenBlock = 0;
    spr::AcousticResult acoustics{};
    bool hasAcoustics = false;
    float hrtfX = 0.0f, hrtfY = 0.0f, hrtfZ = 0.0f;
    float hrtfMinDistance = 1.0f, hrtfMaxDistance = 1.0e7f;
    bool hasHrtfPosition = false;
    bool retired = false;
};

// Freshly created AL objects have default parameters, so the per-block cache must
// forget everything when a voice is (re)built or its early cluster appears.
void resetAppliedSends(SourceSlot& slot) noexcept {
    const float unknown = std::numeric_limits<float>::quiet_NaN();
    slot.appliedRevGain = unknown;
    slot.appliedRevHf = unknown;
    slot.appliedEchoGain = unknown;
    slot.appliedEchoHf = unknown;
    slot.appliedEarlyGain = unknown;
    slot.appliedEarlyHf = unknown;
    slot.appliedRevSlot = 0;
    slot.appliedEchoSlot = 0;
    slot.appliedEarlySlot = 0;
}

// A send value changed enough to be worth an AL round trip. Filters quantise the
// parameter anyway; 1e-4 is far below anything audible.
bool sendValueChanged(float applied, float wanted) noexcept {
    return !(std::abs(applied - wanted) <= 1.0e-4f);
}

BatchRing g_batch;
std::vector<SourceSlot> g_slots;
std::unordered_map<std::uint32_t, std::size_t> g_byChannel;
std::mutex g_mapMutex;

std::atomic<bool> g_running{false};
std::atomic<std::uint64_t> g_submitted{0};
std::atomic<std::uint64_t> g_rendered{0};
std::atomic<std::uint64_t> g_dropped{0};
std::atomic<std::uint64_t> g_suppressed{0};
std::atomic<std::uint32_t> g_retired{0};
std::atomic<std::uint32_t> g_capHits{0};
std::atomic<std::uint64_t> g_blockClock{0};
std::atomic<int> g_rate{0};

constexpr std::size_t kMaxFreeBuffers = 64;
constexpr ALint kMaxQueuedPerSource = 8;
// Loopback HRTF convolution in the vendored OpenAL Soft profile measured about
// 9.5 dB below a dry equal-energy reference at one unit. This ~9.54 dB makeup gain
// restores broadband level; the master bridge's soft limiter remains the peak guard.
constexpr float kHrtfLoudnessCompensation = 3.0f;

std::vector<short> g_pcm;
std::vector<ALuint> g_freeBuffers;

struct HrtfSubmission {
    std::uint32_t channelId = 0;
    int frames = 0;
    float gain = 1.0f;
    float x = 0.0f, y = 0.0f, z = 0.0f;
    float minDistance = 1.0f, maxDistance = 1.0e7f;
    std::array<float, PushSourceRenderer::kMaxFrames> mono{};
};
std::array<HrtfSubmission, PushSourceRenderer::kBatchSlots> g_hrtfPending{};
std::size_t g_hrtfPendingCount = 0;

// Separate loopback device for binaural direct audio. Keeping it separate from the
// existing EFX context lets the master bridge apply its wet permission/tail envelope
// without attenuating or accidentally reverb-processing the HRTF dry return.
class OpenAlHrtfRenderer final {
public:
    using OpenLoopbackFn = ALCdevice* (*)(const ALCchar*);
    using FormatSupportedFn = ALCboolean (*)(ALCdevice*, ALCsizei, ALCenum, ALCenum);
    using RenderSamplesFn = void (*)(ALCdevice*, ALCvoid*, ALCsizei);

    bool initialize(int rate) noexcept {
        if (ready()) return true;
        if (rate < 8000 || rate > 192000 ||
            alcIsExtensionPresent(nullptr, "ALC_SOFT_loopback") != ALC_TRUE) return false;
        auto openLoopback = reinterpret_cast<OpenLoopbackFn>(
            alcGetProcAddress(nullptr, "alcLoopbackOpenDeviceSOFT"));
        if (openLoopback == nullptr) return false;
        device_ = openLoopback(nullptr);
        if (device_ == nullptr) return false;
        auto supports = reinterpret_cast<FormatSupportedFn>(
            alcGetProcAddress(device_, "alcIsRenderFormatSupportedSOFT"));
        render_ = reinterpret_cast<RenderSamplesFn>(
            alcGetProcAddress(device_, "alcRenderSamplesSOFT"));
        if (supports == nullptr || render_ == nullptr ||
            alcIsExtensionPresent(device_, "ALC_SOFT_HRTF") != ALC_TRUE ||
            supports(device_, rate, ALC_STEREO_SOFT, ALC_FLOAT_SOFT) != ALC_TRUE) {
            shutdown();
            return false;
        }
        const ALCint attributes[] = {
            ALC_FORMAT_CHANNELS_SOFT, ALC_STEREO_SOFT,
            ALC_FORMAT_TYPE_SOFT, ALC_FLOAT_SOFT,
            ALC_FREQUENCY, rate,
            ALC_HRTF_SOFT, ALC_TRUE,
            0
        };
        context_ = alcCreateContext(device_, attributes);
        if (context_ == nullptr) {
            shutdown();
            return false;
        }
        ALCcontext* previous = alcGetCurrentContext();
        if (!alcMakeContextCurrent(context_)) {
            shutdown();
            return false;
        }
        ALCint status = ALC_HRTF_DISABLED_SOFT;
        alcGetIntegerv(device_, ALC_HRTF_STATUS_SOFT, 1, &status);
        const bool hrtfActive = status == ALC_HRTF_ENABLED_SOFT ||
                                status == ALC_HRTF_HEADPHONES_DETECTED_SOFT;
        alcMakeContextCurrent(previous);
        if (!hrtfActive || alcGetError(device_) != ALC_NO_ERROR) {
            shutdown();
            return false;
        }
        rate_ = rate;
        pcm_.assign(PushSourceRenderer::kMaxFrames, 0);
        freeBuffers_.reserve(PushSourceRenderer::kMaxSources * 2);
        byChannel_.reserve(PushSourceRenderer::kMaxSources);
        return true;
    }

    bool ready() const noexcept { return device_ != nullptr && context_ != nullptr && render_ != nullptr; }

    void render(const HrtfSubmission* submissions, std::size_t count, float* output,
                int frames, bool enabled) noexcept {
        if (output == nullptr || frames <= 0) return;
        const std::size_t outputSamples = static_cast<std::size_t>(frames) * 2u;
        std::fill_n(output, outputSamples, 0.0f);
        if (!ready()) return;
        ALCcontext* previous = alcGetCurrentContext();
        if (!alcMakeContextCurrent(context_)) return;
        if (!enabled) {
            for (auto& slot : slots_) {
                if (slot.source != 0) clearSlot(slot);
            }
            alcMakeContextCurrent(previous);
            return;
        }

        ++frame_;
        // Drop any AL error left behind by an earlier block. A single dead source handle
        // must never be mistaken for a failure of this block's render: every HRTF voice
        // has its FMOD dry path muted by the channel tap, so discarding the block silences
        // all of them at once.
        while (alGetError() != AL_NO_ERROR) {}
        for (std::size_t i = 0; i < count; ++i) {
            const auto& input = submissions[i];
            if (input.channelId == 0 || input.frames <= 0 ||
                !std::isfinite(input.x) || !std::isfinite(input.y) ||
                !std::isfinite(input.z)) continue;
            Slot* slot = findOrCreate(input.channelId);
            if (slot == nullptr || !createSource(*slot)) continue;
            unqueue(*slot);
            ALint queued = 0;
            alGetSourcei(slot->source, AL_BUFFERS_QUEUED, &queued);
            const int sampleFrames = std::min(input.frames, PushSourceRenderer::kMaxFrames);
            if (queued < 4 && sampleFrames > 0) {
                const float gain = std::isfinite(input.gain)
                    ? std::clamp(input.gain, 0.0f, 4.0f) : 0.0f;
                for (int f = 0; f < sampleFrames; ++f) {
                    const float v = std::isfinite(input.mono[static_cast<std::size_t>(f)])
                        ? std::clamp(input.mono[static_cast<std::size_t>(f)] * gain, -1.0f, 1.0f)
                        : 0.0f;
                    pcm_[static_cast<std::size_t>(f)] = static_cast<short>(v * 32767.0f);
                }
                const ALuint buffer = acquire();
                if (buffer != 0) {
                    alBufferData(buffer, AL_FORMAT_MONO16, pcm_.data(),
                                 static_cast<ALsizei>(sampleFrames * sizeof(short)), rate_);
                    alSourceQueueBuffers(slot->source, 1, &buffer);
                    if (alGetError() != AL_NO_ERROR) recycle(buffer);
                }
            }
            alSourcef(slot->source, AL_REFERENCE_DISTANCE, input.minDistance);
            alSourcef(slot->source, AL_MAX_DISTANCE, input.maxDistance);
            alSource3f(slot->source, AL_POSITION, input.x, input.y, input.z);
            ALint state = 0;
            alGetSourcei(slot->source, AL_SOURCE_STATE, &state);
            if (state != AL_PLAYING) alSourcePlay(slot->source);
            slot->lastTouched = frame_;
        }

        render_(device_, output, frames);
        // AL_GAIN is constrained by AL_MAX_GAIN (default 1.0 on OpenAL Soft), so
        // loudness makeup must be applied to the float loopback return, not the source.
        for (std::size_t i = 0; i < outputSamples; ++i) output[i] *= kHrtfLoudnessCompensation;
        for (auto& slot : slots_) {
            if (slot.source != 0 && frame_ - slot.lastTouched > 120) clearSlot(slot);
        }
        // A per-source AL error (stolen/vanished handle, refused queue) is that source's
        // problem and is already handled where it happens. Only a DEVICE error means the
        // loopback render itself is unreliable, and only then is the block discarded.
        (void)alGetError();
        if (alcGetError(device_) != ALC_NO_ERROR)
            std::fill_n(output, outputSamples, 0.0f);
        alcMakeContextCurrent(previous);
    }

    void retire(std::uint32_t channelId) noexcept {
        if (!ready() || channelId == 0) return;
        ALCcontext* previous = alcGetCurrentContext();
        if (!alcMakeContextCurrent(context_)) return;
        const auto it = byChannel_.find(channelId);
        if (it != byChannel_.end() && it->second < slots_.size()) {
            clearSlot(slots_[it->second]);
        }
        alcMakeContextCurrent(previous);
    }

    void shutdown() noexcept {
        const ALCcontext* previous = alcGetCurrentContext();
        if (context_ && previous != context_) alcMakeContextCurrent(context_);
        for (auto& slot : slots_) if (slot.source != 0) clearSlot(slot);
        if (!freeBuffers_.empty())
            alDeleteBuffers(static_cast<ALsizei>(freeBuffers_.size()), freeBuffers_.data());
        freeBuffers_.clear();
        slots_.fill(Slot{});
        byChannel_.clear();
        pcm_.clear();
        if (context_) {
            if (alcGetCurrentContext() == context_)
                alcMakeContextCurrent(previous == context_ ? nullptr : const_cast<ALCcontext*>(previous));
            alcDestroyContext(context_);
        }
        context_ = nullptr;
        if (device_) alcCloseDevice(device_);
        device_ = nullptr;
        render_ = nullptr;
        rate_ = 0;
        frame_ = 0;
    }

private:
    struct Slot {
        std::uint32_t channelId = 0;
        ALuint source = 0;
        std::uint64_t lastTouched = 0;
    };

    ALuint acquire() noexcept {
        if (!freeBuffers_.empty()) {
            const ALuint result = freeBuffers_.back();
            freeBuffers_.pop_back();
            return result;
        }
        ALuint result = 0;
        alGenBuffers(1, &result);
        return result;
    }

    void recycle(ALuint buffer) noexcept {
        if (buffer == 0) return;
        if (freeBuffers_.size() < PushSourceRenderer::kMaxSources * 2) freeBuffers_.push_back(buffer);
        else alDeleteBuffers(1, &buffer);
    }

    void unqueue(Slot& slot) noexcept {
        if (slot.source == 0) return;
        ALint processed = 0;
        alGetSourcei(slot.source, AL_BUFFERS_PROCESSED, &processed);
        while (processed-- > 0) {
            ALuint buffer = 0;
            alSourceUnqueueBuffers(slot.source, 1, &buffer);
            recycle(buffer);
        }
    }

    Slot* findOrCreate(std::uint32_t channelId) noexcept {
        auto it = byChannel_.find(channelId);
        if (it != byChannel_.end()) {
            if (it->second < slots_.size() && slots_[it->second].channelId == channelId)
                return &slots_[it->second];
            byChannel_.erase(it);
        }
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            if (slots_[i].channelId != 0) continue;
            slots_[i] = Slot{};
            slots_[i].channelId = channelId;
            byChannel_[channelId] = i;
            return &slots_[i];
        }
        return nullptr;
    }

    bool createSource(Slot& slot) noexcept {
        if (slot.source != 0) return true;
        alGenSources(1, &slot.source);
        if (slot.source == 0) return false;
        alSourcei(slot.source, AL_SOURCE_RELATIVE, AL_TRUE);
        // This tap precedes FMOD's spatial panner/attenuation. Keep OpenAL's inverse
        // distance model, but publish each channel's FMOD min/max range so its
        // reference distance and far clamp match the original source instead of using
        // a hard-coded one-unit reference for every sound.
        alSourcef(slot.source, AL_ROLLOFF_FACTOR, 1.0f);
        alSourcef(slot.source, AL_REFERENCE_DISTANCE, 1.0f);
        alSourcef(slot.source, AL_MAX_DISTANCE, 1.0e7f);
        alSourcef(slot.source, AL_GAIN, 1.0f);
        return alGetError() == AL_NO_ERROR;
    }

    void clearSlot(Slot& slot) noexcept {
        if (slot.channelId != 0) {
            const auto it = byChannel_.find(slot.channelId);
            const auto index = static_cast<std::size_t>(&slot - slots_.data());
            if (it != byChannel_.end() && it->second == index) byChannel_.erase(it);
        }
        if (slot.source != 0) {
            alSourceStop(slot.source);
            ALint queued = 0;
            alGetSourcei(slot.source, AL_BUFFERS_QUEUED, &queued);
            while (queued-- > 0) {
                ALuint buffer = 0;
                alSourceUnqueueBuffers(slot.source, 1, &buffer);
                recycle(buffer);
            }
            alDeleteSources(1, &slot.source);
        }
        slot = Slot{};
    }

    ALCdevice* device_ = nullptr;
    ALCcontext* context_ = nullptr;
    RenderSamplesFn render_ = nullptr;
    int rate_ = 0;
    std::uint64_t frame_ = 0;
    std::array<Slot, PushSourceRenderer::kMaxSources> slots_{};
    std::unordered_map<std::uint32_t, std::size_t> byChannel_;
    std::vector<ALuint> freeBuffers_;
    std::vector<short> pcm_;
};

OpenAlHrtfRenderer g_hrtfRenderer;
std::atomic<bool> g_hrtfRequested{false};
std::atomic<bool> g_hrtfAvailable{false};

bool appendHrtfSubmission(const PushSourceRenderer::Block& block) noexcept {
    if (!g_hrtfRequested.load(std::memory_order_acquire) ||
        g_hrtfPendingCount >= g_hrtfPending.size()) return false;
    HrtfSubmission& submission = g_hrtfPending[g_hrtfPendingCount];
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        const auto it = g_byChannel.find(block.channelId);
        if (it == g_byChannel.end() || it->second >= g_slots.size()) return false;
        const SourceSlot& slot = g_slots[it->second];
        if (!slot.inUse || slot.retired || !slot.hasHrtfPosition) return false;
        submission.x = slot.hrtfX;
        submission.y = slot.hrtfY;
        submission.z = slot.hrtfZ;
        submission.minDistance = slot.hrtfMinDistance;
        submission.maxDistance = slot.hrtfMaxDistance;
    }
    submission.channelId = block.channelId;
    submission.frames = std::clamp(block.frames, 0, PushSourceRenderer::kMaxFrames);
    submission.gain = block.gain;
    std::copy_n(block.mono.begin(), static_cast<std::size_t>(submission.frames),
                submission.mono.begin());
    ++g_hrtfPendingCount;
    return true;
}

void renderHrtfPending(float* output, int frames) noexcept {
    std::array<float, PushSourceRenderer::kMaxFrames * PushSourceRenderer::kChannels> scratch{};
    float* destination = output != nullptr ? output : scratch.data();
    g_hrtfRenderer.render(g_hrtfPending.data(), g_hrtfPendingCount, destination,
                          frames, PushSourceRenderer::hrtfEnabled());
    g_hrtfPendingCount = 0;
}

void recycleBuffer(ALuint buf) noexcept {
    if (buf == 0) return;
    if (g_freeBuffers.size() < kMaxFreeBuffers) {
        g_freeBuffers.push_back(buf);
    } else {
        alDeleteBuffers(1, &buf);
    }
}

ALuint acquireBuffer() noexcept {
    if (!g_freeBuffers.empty()) {
        const ALuint buf = g_freeBuffers.back();
        g_freeBuffers.pop_back();
        return buf;
    }
    ALuint buf = 0;
    alGenBuffers(1, &buf);
    return buf;
}

void unqueueFinished(ALuint source) noexcept {
    if (source == 0) return;
    ALint processed = 0;
    alGetSourcei(source, AL_BUFFERS_PROCESSED, &processed);
    while (processed-- > 0) {
        ALuint done = 0;
        alSourceUnqueueBuffers(source, 1, &done);
        recycleBuffer(done);
    }
}

void destroy(SourceSlot& slot) noexcept {
    if (slot.source != 0) {
        alSourceStop(slot.source);
        alSource3i(slot.source, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 0, AL_FILTER_NULL);
        alSource3i(slot.source, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 1, AL_FILTER_NULL);
        if (slot.earlySlot) alSource3i(slot.source, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 2, AL_FILTER_NULL);
        alSourcei(slot.source, AL_DIRECT_FILTER, AL_FILTER_NULL);
        ALint queued = 0;
        alGetSourcei(slot.source, AL_BUFFERS_QUEUED, &queued);
        while (queued-- > 0) {
            ALuint buf = 0;
            alSourceUnqueueBuffers(slot.source, 1, &buf);
            if (buf != 0) alDeleteBuffers(1, &buf);
        }
        alDeleteSources(1, &slot.source);
        slot.source = 0;
    }
    if (slot.reverbFilter != 0) {
        alDeleteFilters(1, &slot.reverbFilter);
        slot.reverbFilter = 0;
    }
    if (slot.echoFilter != 0) {
        alDeleteFilters(1, &slot.echoFilter);
        slot.echoFilter = 0;
    }
    if (slot.earlySlot) alDeleteAuxiliaryEffectSlots(1, &slot.earlySlot);
    if (slot.earlyEffect) alDeleteEffects(1, &slot.earlyEffect);
    if (slot.earlyFilter) alDeleteFilters(1, &slot.earlyFilter);
    slot.earlySlot = slot.earlyEffect = slot.earlyFilter = 0;
    slot.earlyUnavailable = false;
    slot.earlyDelay = -1.0f;
    slot.born = false;
}

// Optional independent early cluster per source. The existing room/echo sends
// remain untouched. Failure or fewer than three sends falls back to those sends.
bool ensureEarly(SourceSlot& slot) noexcept {
    if (slot.earlySlot) return true;
    if (slot.earlyUnavailable) return false;
    slot.earlyUnavailable = true;
    ALCcontext* context = alcGetCurrentContext();
    ALCdevice* device = context ? alcGetContextsDevice(context) : nullptr;
    ALCint sends = 0;
    if (!device) return false;
    alcGetIntegerv(device, ALC_MAX_AUXILIARY_SENDS, 1, &sends);
    if (sends < 3 || alcGetError(device) != ALC_NO_ERROR) return false;
    while (alGetError() != AL_NO_ERROR) {}
    alGenEffects(1, &slot.earlyEffect);
    if (slot.earlyEffect) {
        alEffecti(slot.earlyEffect, AL_EFFECT_TYPE, AL_EFFECT_EAXREVERB);
        alEffectf(slot.earlyEffect, AL_EAXREVERB_REFLECTIONS_GAIN, 0.5f);
        alEffectf(slot.earlyEffect, AL_EAXREVERB_LATE_REVERB_GAIN, 0.0f);
        alGenAuxiliaryEffectSlots(1, &slot.earlySlot);
        alGenFilters(1, &slot.earlyFilter);
    }
    if (!slot.earlyEffect || !slot.earlySlot || !slot.earlyFilter || alGetError() != AL_NO_ERROR) {
        if (slot.earlySlot) alDeleteAuxiliaryEffectSlots(1, &slot.earlySlot);
        if (slot.earlyEffect) alDeleteEffects(1, &slot.earlyEffect);
        if (slot.earlyFilter) alDeleteFilters(1, &slot.earlyFilter);
        slot.earlySlot = slot.earlyEffect = slot.earlyFilter = 0;
        return false;
    }
    alFilteri(slot.earlyFilter, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
    alFilterf(slot.earlyFilter, AL_LOWPASS_GAIN, 0.0f);
    alFilterf(slot.earlyFilter, AL_LOWPASS_GAINHF, 1.0f);
    alAuxiliaryEffectSloti(slot.earlySlot, AL_EFFECTSLOT_EFFECT, static_cast<ALint>(slot.earlyEffect));
    if (alGetError() != AL_NO_ERROR) {
        alDeleteAuxiliaryEffectSlots(1, &slot.earlySlot); alDeleteEffects(1, &slot.earlyEffect);
        alDeleteFilters(1, &slot.earlyFilter);
        slot.earlySlot = slot.earlyEffect = slot.earlyFilter = 0;
        return false;
    }
    // Brand new early cluster: its filter defaults are unknown to the cache.
    slot.appliedEarlyGain = std::numeric_limits<float>::quiet_NaN();
    slot.appliedEarlyHf = std::numeric_limits<float>::quiet_NaN();
    slot.appliedEarlySlot = 0;
    slot.earlyUnavailable = false;
    return true;
}

bool birth(SourceSlot& slot) noexcept {
    if (slot.born) return true;
    while (alGetError() != AL_NO_ERROR) {}
    slot.source = 0;
    slot.reverbFilter = 0;
    slot.echoFilter = 0;
    alGenSources(1, &slot.source);
    if (slot.source == 0) return false;

    alSourcei(slot.source, AL_LOOPING, AL_FALSE);
    alSourcei(slot.source, AL_SOURCE_RELATIVE, AL_TRUE);
    alSource3f(slot.source, AL_POSITION, 0.0f, 0.0f, 0.0f);

    // Wet only: dry path is always muted so FMOD's mix supplies untouched dry audio.
    ALuint mute = 0;
    alGenFilters(1, &mute);
    if (mute == 0) {
        destroy(slot);
        return false;
    }
    alFilteri(mute, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
    alFilterf(mute, AL_LOWPASS_GAIN, 0.0f);
    alFilterf(mute, AL_LOWPASS_GAINHF, 0.0f);
    alSourcei(slot.source, AL_DIRECT_FILTER, static_cast<ALint>(mute));
    alDeleteFilters(1, &mute);

    // Dedicated per-source send filters so channels never clobber the master bridge
    // filters or feed reverb slots at uncontrolled unity gain.
    ALuint filters[2]{0, 0};
    alGenFilters(2, filters);
    slot.reverbFilter = filters[0];
    slot.echoFilter = filters[1];
    if (slot.reverbFilter == 0 || slot.echoFilter == 0) {
        destroy(slot);
        return false;
    }
    for (ALuint f : filters) {
        alFilteri(f, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
        alFilterf(f, AL_LOWPASS_GAIN, 0.0f);
        alFilterf(f, AL_LOWPASS_GAINHF, 1.0f);
    }

    alSource3i(slot.source, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 0, AL_FILTER_NULL);
    alSource3i(slot.source, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 1, AL_FILTER_NULL);
    if (alGetError() != AL_NO_ERROR) {
        destroy(slot);
        return false;
    }
    slot.born = true;
    resetAppliedSends(slot);
    return true;
}

void silenceSlotSends(SourceSlot& slot, ALuint reverbSlot, ALuint echoSlot) noexcept {
    if (!slot.born || slot.source == 0) return;
    // Whatever this path writes, the per-block cache must agree with it.
    slot.appliedRevGain = 0.0f;
    slot.appliedRevHf = 1.0f;
    slot.appliedEchoGain = 0.0f;
    slot.appliedEchoHf = 1.0f;
    slot.appliedEarlyGain = 0.0f;
    slot.appliedEarlyHf = 1.0f;
    if (slot.reverbFilter != 0) {
        alFilterf(slot.reverbFilter, AL_LOWPASS_GAIN, 0.0f);
        alFilterf(slot.reverbFilter, AL_LOWPASS_GAINHF, 1.0f);
        if (reverbSlot != 0)
            alSource3i(slot.source, AL_AUXILIARY_SEND_FILTER,
                       static_cast<ALint>(reverbSlot), 0, static_cast<ALint>(slot.reverbFilter));
    }
    if (slot.earlyFilter != 0) alFilterf(slot.earlyFilter, AL_LOWPASS_GAIN, 0.0f);
    if (slot.echoFilter != 0) {
        alFilterf(slot.echoFilter, AL_LOWPASS_GAIN, 0.0f);
        alFilterf(slot.echoFilter, AL_LOWPASS_GAINHF, 1.0f);
        if (echoSlot != 0)
            alSource3i(slot.source, AL_AUXILIARY_SEND_FILTER,
                       static_cast<ALint>(echoSlot), 1, static_cast<ALint>(slot.echoFilter));
    }
}

SourceSlot* claimOrFindLocked(std::uint32_t channelId) noexcept {
    auto it = g_byChannel.find(channelId);
    if (it != g_byChannel.end() && it->second < g_slots.size())
        return &g_slots[it->second];
    for (std::size_t i = 0; i < g_slots.size(); ++i) {
        if (!g_slots[i].inUse) {
            g_slots[i] = SourceSlot{};
            g_slots[i].channelId = channelId;
            g_slots[i].inUse = true;
            g_byChannel[channelId] = i;
            return &g_slots[i];
        }
    }
    g_capHits.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
}

void sweepRetiredAndFinished(ALuint reverbSlot, ALuint echoSlot, bool muteAll) noexcept {
    for (auto& slot : g_slots) {
        bool doDestroy = false;
        bool active = false;
        {
            std::lock_guard<std::mutex> lock(g_mapMutex);
            active = slot.inUse;
            doDestroy = slot.inUse && slot.retired;
        }
        if (!active) continue;
        if (doDestroy) {
            const std::uint32_t retiredChannelId = slot.channelId;
            destroy(slot);
            g_hrtfRenderer.retire(retiredChannelId);
            std::lock_guard<std::mutex> lock(g_mapMutex);
            slot.inUse = false;
            slot.retired = false;
            slot.hasAcoustics = false;
            slot.channelId = 0;
            continue;
        }
        if (slot.born) {
            if (muteAll) silenceSlotSends(slot, reverbSlot, echoSlot);
            unqueueFinished(slot.source);
        }
    }
}

bool computeFiniteSends(const spr::AcousticResult& a, bool reverbEnabled, bool echoEnabled,
                        float reverbScale, float& outReverbGain, float& outReverbHf,
                        float& outEchoGain, float& outEchoHf) noexcept {
    outReverbGain = 0.0f;
    outReverbHf = 1.0f;
    outEchoGain = 0.0f;
    outEchoHf = 1.0f;
    if (!a.evaluated) return false;
    if (!std::isfinite(a.echoSendGain)) return false;
    float maxRev = 0.0f;
    float weightedHf = 0.0f;
    float weightSum = 0.0f;
    for (std::size_t i = 0; i < a.sendGain.size(); ++i) {
        if (!std::isfinite(a.sendGain[i])) return false;
        const float g = std::clamp(a.sendGain[i], 0.0f, 1.0f);
        const float c = std::isfinite(a.sendCutoff[i])
            ? std::clamp(a.sendCutoff[i], 0.0f, 1.0f) : 1.0f;
        maxRev = std::max(maxRev, g);
        weightedHf += g * c;
        weightSum += g;
    }
    const float scale = std::isfinite(reverbScale) ? std::clamp(reverbScale, 0.0f, 1.0f) : 0.0f;
    if (reverbEnabled && maxRev > 1.0e-5f && scale > 1.0e-5f) {
        outReverbGain = std::clamp(maxRev * scale, 0.0f, 1.0f);
        outReverbHf = weightSum > 1.0e-6f
            ? std::clamp(weightedHf / weightSum, 0.0f, 1.0f) : 1.0f;
    }
    if (echoEnabled && a.echoSendGain > 1.0e-5f) {
        outEchoGain = std::clamp(a.echoSendGain, 0.0f, 1.0f);
        outEchoHf = std::isfinite(a.sendCutoff[1])
            ? std::clamp(a.sendCutoff[1], 0.0f, 1.0f) : 1.0f;
    }
    return outReverbGain > 1.0e-5f || outEchoGain > 1.0e-5f;
}

}  // namespace

bool PushSourceRenderer::start(int sampleRate) noexcept {
    if (g_running.load(std::memory_order_acquire)) return true;
    if (sampleRate < 8000 || sampleRate > 192000) return false;
    if (alcGetCurrentContext() == nullptr) return false;

    g_batch.reset();
    g_hrtfPendingCount = 0;
    g_hrtfRequested.store(false, std::memory_order_release);
    const bool hrtfReady = g_hrtfRenderer.initialize(sampleRate);
    g_hrtfAvailable.store(hrtfReady, std::memory_order_release);
    if (hrtfReady) {
        SPZR_LOGI("OpenAL Soft HRTF loopback initialized (rate={} Hz)", sampleRate);
    } else {
        SPZR_LOGI("OpenAL Soft HRTF unavailable; direct channels remain on FMOD dry path");
    }
    g_submitted.store(0, std::memory_order_relaxed);
    g_rendered.store(0, std::memory_order_relaxed);
    g_dropped.store(0, std::memory_order_relaxed);
    g_suppressed.store(0, std::memory_order_relaxed);
    g_retired.store(0, std::memory_order_relaxed);
    g_capHits.store(0, std::memory_order_relaxed);
    g_blockClock.store(0, std::memory_order_relaxed);
    g_rate.store(sampleRate, std::memory_order_relaxed);
    g_pcm.assign(static_cast<std::size_t>(kMaxFrames) * kChannels, 0);
    g_freeBuffers.clear();
    g_freeBuffers.reserve(kMaxFreeBuffers);
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_slots.assign(kMaxSources, SourceSlot{});
        g_byChannel.clear();
    }
    g_running.store(true, std::memory_order_release);
    SPZR_LOGI("per-source renderer started (rate={} Hz, cap={} sources)", sampleRate,
              static_cast<int>(kMaxSources));
    return true;
}

bool PushSourceRenderer::running() noexcept {
    return g_running.load(std::memory_order_acquire);
}

void PushSourceRenderer::stop() noexcept {
    if (!g_running.exchange(false, std::memory_order_acq_rel)) return;
    g_hrtfRequested.store(false, std::memory_order_release);
    g_hrtfAvailable.store(false, std::memory_order_release);
    g_hrtfRenderer.shutdown();
    g_hrtfPendingCount = 0;
    std::vector<SourceSlot> retiring;
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_byChannel.clear();
        retiring.swap(g_slots);
    }
    if (alcGetCurrentContext() != nullptr) {
        for (auto& slot : retiring) {
            if (slot.born) destroy(slot);
        }
        if (!g_freeBuffers.empty()) {
            alDeleteBuffers(static_cast<ALsizei>(g_freeBuffers.size()), g_freeBuffers.data());
        }
    }
    g_freeBuffers.clear();
    g_batch.reset();
    g_pcm.clear();
    SPZR_LOGI("per-source renderer stopped (rendered={}, suppressed={}, dropped={}, retired={})",
              static_cast<unsigned long long>(g_rendered.load()),
              static_cast<unsigned long long>(g_suppressed.load()),
              static_cast<unsigned long long>(g_dropped.load()),
              static_cast<unsigned long long>(g_retired.load()));
}

bool PushSourceRenderer::submit(std::uint32_t channelId, const float* samples, int frames,
                                int channels, float gain) noexcept {
    if (!g_running.load(std::memory_order_acquire) || channelId == 0 ||
        samples == nullptr || frames <= 0 || channels <= 0)
        return false;
    std::size_t pos = 0;
    Block* block = g_batch.tryAcquireProducer(pos);
    if (block == nullptr) {
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const int count = std::min(frames, kMaxFrames);
    block->channelId = channelId;
    block->frames = count;
    block->gain = std::isfinite(gain) ? std::clamp(gain, 0.0f, 4.0f) : 0.0f;
    const int chans = std::max(1, std::min(channels, kChannels));
    const float invChans = 1.0f / static_cast<float>(chans);
    for (int i = 0; i < count; ++i) {
        float sum = 0.0f;
        for (int c = 0; c < chans; ++c) {
            const float s = samples[static_cast<std::size_t>(i) *
                                        static_cast<std::size_t>(channels) +
                                    static_cast<std::size_t>(c)];
            if (std::isfinite(s)) sum += std::clamp(s, -4.0f, 4.0f);
        }
        block->mono[static_cast<std::size_t>(i)] = sum * invChans;
    }
    g_batch.publish(pos);
    g_submitted.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void PushSourceRenderer::publishChannelAcoustics(std::uint32_t channelId,
                                                 const spr::AcousticResult& acoustics) noexcept {
    if (!g_running.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(g_mapMutex);
    SourceSlot* slot = claimOrFindLocked(channelId);
    if (slot == nullptr) return;
    slot->acoustics = acoustics;
    slot->hasAcoustics = true;
}

bool PushSourceRenderer::publishChannelHrtfPosition(std::uint32_t channelId,
                                                   float x, float y, float z,
                                                   float minDistance,
                                                   float maxDistance) noexcept {
    if (!g_running.load(std::memory_order_acquire) || channelId == 0 ||
        !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
        !std::isfinite(minDistance) || !std::isfinite(maxDistance) ||
        minDistance <= 1.0e-4f || maxDistance < minDistance) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_mapMutex);
    SourceSlot* slot = claimOrFindLocked(channelId);
    if (slot == nullptr) return false;
    slot->hrtfX = std::clamp(x, -1.0e7f, 1.0e7f);
    slot->hrtfY = std::clamp(y, -1.0e7f, 1.0e7f);
    slot->hrtfZ = std::clamp(z, -1.0e7f, 1.0e7f);
    slot->hrtfMinDistance = std::clamp(minDistance, 1.0e-3f, 1.0e7f);
    slot->hrtfMaxDistance = std::clamp(maxDistance, slot->hrtfMinDistance, 1.0e7f);
    slot->hasHrtfPosition = true;
    return true;
}

void PushSourceRenderer::clearChannelHrtfPosition(std::uint32_t channelId) noexcept {
    if (channelId == 0) return;
    std::lock_guard<std::mutex> lock(g_mapMutex);
    const auto it = g_byChannel.find(channelId);
    if (it == g_byChannel.end() || it->second >= g_slots.size()) return;
    g_slots[it->second].hasHrtfPosition = false;
}

bool PushSourceRenderer::setHrtfEnabled(bool enabled) noexcept {
    const bool canEnable = enabled && g_running.load(std::memory_order_acquire) &&
        g_hrtfAvailable.load(std::memory_order_acquire);
    g_hrtfRequested.store(canEnable, std::memory_order_release);
    return !enabled || canEnable;
}

bool PushSourceRenderer::hrtfEnabled() noexcept {
    return g_hrtfRequested.load(std::memory_order_acquire) &&
           g_hrtfAvailable.load(std::memory_order_acquire);
}

bool PushSourceRenderer::hrtfAvailable() noexcept {
    return g_hrtfAvailable.load(std::memory_order_acquire);
}

void PushSourceRenderer::retire(std::uint32_t channelId) noexcept {
    std::lock_guard<std::mutex> lock(g_mapMutex);
    const auto it = g_byChannel.find(channelId);
    if (it == g_byChannel.end()) return;
    const std::size_t index = it->second;
    if (index < g_slots.size()) {
        g_slots[index].retired = true;
        g_slots[index].hasAcoustics = false;
    }
    g_byChannel.erase(it);
    g_retired.fetch_add(1, std::memory_order_relaxed);
}

void PushSourceRenderer::pump(float* out, int frames) noexcept {
    pumpGated(out, frames, true, true, true, 1.0f);
}

void PushSourceRenderer::pumpGated(float* out, int frames, bool allowInput,
                                   bool reverbEnabled, bool echoEnabled,
                                   float reverbScale, float* hrtfOut) noexcept {
    if (!g_running.load(std::memory_order_acquire) || out == nullptr || frames <= 0) return;
    g_hrtfPendingCount = 0;
    const ALuint reverbSlot = OpenAlSoftEfx::sharedReverbSlot();
    const ALuint echoSlot = OpenAlSoftEfx::sharedEchoSlot();

    // Gate closed: drain every pending source block so the mixer ring never backs up,
    // mute every per-source send filter so zero new signal reaches the shared EFX
    // slots, and leave any already-running effect tail untouched to decay naturally.
    if (!allowInput || (!reverbEnabled && !echoEnabled)) {
        while (Block* block = g_batch.consumer()) {
            appendHrtfSubmission(*block);
            g_suppressed.fetch_add(1, std::memory_order_relaxed);
            g_batch.release();
        }
        sweepRetiredAndFinished(reverbSlot, echoSlot, true);
        renderHrtfPending(hrtfOut, frames);
        return;
    }

    sweepRetiredAndFinished(reverbSlot, echoSlot, false);

    const int maxFrames = std::min(frames, kMaxFrames);
    while (Block* block = g_batch.consumer()) {
        appendHrtfSubmission(*block);
        SourceSlot* slot = nullptr;
        spr::AcousticResult acoustics{};
        bool have = false;
        {
            std::lock_guard<std::mutex> lock(g_mapMutex);
            slot = claimOrFindLocked(block->channelId);
            if (slot != nullptr) {
                acoustics = slot->acoustics;
                have = slot->hasAcoustics && !slot->retired;
            }
        }
        if (slot == nullptr) {
            g_dropped.fetch_add(1, std::memory_order_relaxed);
            g_batch.release();
            continue;
        }
        if (!birth(*slot)) {
            g_dropped.fetch_add(1, std::memory_order_relaxed);
            g_batch.release();
            continue;
        }
        unqueueFinished(slot->source);

        float revGain = 0.0f, revHf = 1.0f, echoGain = 0.0f, echoHf = 1.0f;
        const bool sendAllowed = have && computeFiniteSends(
            acoustics, reverbEnabled && reverbSlot != 0, echoEnabled && echoSlot != 0,
            reverbScale, revGain, revHf, echoGain, echoHf);

        if (!sendAllowed) {
            silenceSlotSends(*slot, reverbSlot, echoSlot);
            g_suppressed.fetch_add(1, std::memory_order_relaxed);
            g_batch.release();
            continue;
        }

        const int count = std::min(block->frames, maxFrames);
        ALint alreadyQueued = 0;
        alGetSourcei(slot->source, AL_BUFFERS_QUEUED, &alreadyQueued);
        if (count > 0 && alreadyQueued < kMaxQueuedPerSource) {
            const float gain = std::isfinite(block->gain)
                ? std::clamp(block->gain, 0.0f, 4.0f) : 0.0f;
            for (int i = 0; i < count * kChannels; ++i) {
                const float raw = block->mono[static_cast<std::size_t>(i / kChannels)];
                const float v = std::isfinite(raw)
                    ? std::clamp(raw * gain, -1.0f, 1.0f) : 0.0f;
                g_pcm[static_cast<std::size_t>(i)] = static_cast<short>(v * 32767.0f);
            }
            const ALuint queued = acquireBuffer();
            if (queued != 0) {
                alBufferData(queued, AL_FORMAT_STEREO16, g_pcm.data(),
                             static_cast<ALsizei>(static_cast<std::size_t>(count) * kChannels *
                                                  sizeof(short)),
                             g_rate.load(std::memory_order_relaxed));
                alSourceQueueBuffers(slot->source, 1, &queued);
                if (alGetError() != AL_NO_ERROR) alDeleteBuffers(1, &queued);
            }
        }

        if (reverbSlot != 0) {
            if (sendValueChanged(slot->appliedRevGain, revGain)) {
                alFilterf(slot->reverbFilter, AL_LOWPASS_GAIN, revGain);
                slot->appliedRevGain = revGain;
            }
            if (sendValueChanged(slot->appliedRevHf, revHf)) {
                alFilterf(slot->reverbFilter, AL_LOWPASS_GAINHF, revHf);
                slot->appliedRevHf = revHf;
            }
            // The bind only changes when the shared slot itself is rebuilt.
            if (slot->appliedRevSlot != reverbSlot) {
                alSource3i(slot->source, AL_AUXILIARY_SEND_FILTER,
                           static_cast<ALint>(reverbSlot), 0,
                           static_cast<ALint>(slot->reverbFilter));
                slot->appliedRevSlot = reverbSlot;
            }
        }
        if (echoSlot != 0) {
            if (sendValueChanged(slot->appliedEchoGain, echoGain)) {
                alFilterf(slot->echoFilter, AL_LOWPASS_GAIN, echoGain);
                slot->appliedEchoGain = echoGain;
            }
            if (sendValueChanged(slot->appliedEchoHf, echoHf)) {
                alFilterf(slot->echoFilter, AL_LOWPASS_GAINHF, echoHf);
                slot->appliedEchoHf = echoHf;
            }
            if (slot->appliedEchoSlot != echoSlot) {
                alSource3i(slot->source, AL_AUXILIARY_SEND_FILTER,
                           static_cast<ALint>(echoSlot), 1,
                           static_cast<ALint>(slot->echoFilter));
                slot->appliedEchoSlot = echoSlot;
            }
        }

        // Send 2 belongs to this source's early-only EAX cluster. Its input
        // comes from the already authorized per-source wet gain; no return is
        // introduced if authorization, room reverb, or fresh data is absent.
        const float earlyGain = reverbEnabled && std::isfinite(acoustics.rtEarlySendGain)
            ? std::clamp(acoustics.rtEarlySendGain * reverbScale, 0.0f, 0.1f) : 0.0f;
        if (earlyGain > 1.0e-5f && std::isfinite(acoustics.rtEarlyDelaySeconds) && ensureEarly(*slot)) {
            const float delay = std::clamp(acoustics.rtEarlyDelaySeconds,
                                           AL_EAXREVERB_MIN_REFLECTIONS_DELAY,
                                           AL_EAXREVERB_MAX_REFLECTIONS_DELAY);
            if (slot->earlyDelay < 0 || std::abs(delay - slot->earlyDelay) >= 0.002f) {
                alEffectf(slot->earlyEffect, AL_EAXREVERB_REFLECTIONS_DELAY, delay);
                alAuxiliaryEffectSloti(slot->earlySlot, AL_EFFECTSLOT_EFFECT,
                                       static_cast<ALint>(slot->earlyEffect));
                slot->earlyDelay = delay;
            }
            if (sendValueChanged(slot->appliedEarlyGain, earlyGain)) {
                alFilterf(slot->earlyFilter, AL_LOWPASS_GAIN, earlyGain);
                slot->appliedEarlyGain = earlyGain;
            }
            if (sendValueChanged(slot->appliedEarlyHf, revHf)) {
                alFilterf(slot->earlyFilter, AL_LOWPASS_GAINHF, revHf);
                slot->appliedEarlyHf = revHf;
            }
            if (slot->appliedEarlySlot != slot->earlySlot) {
                alSource3i(slot->source, AL_AUXILIARY_SEND_FILTER,
                           static_cast<ALint>(slot->earlySlot),
                           2, static_cast<ALint>(slot->earlyFilter));
                slot->appliedEarlySlot = slot->earlySlot;
            }
        } else if (slot->earlyFilter && !(slot->appliedEarlyGain == 0.0f)) {
            alFilterf(slot->earlyFilter, AL_LOWPASS_GAIN, 0.0f);
            slot->appliedEarlyGain = 0.0f;
        }

        ALint playing = 0;
        alGetSourcei(slot->source, AL_SOURCE_STATE, &playing);
        if (playing != AL_PLAYING) alSourcePlay(slot->source);

        slot->lastSeenBlock = g_blockClock.fetch_add(1, std::memory_order_relaxed) + 1;
        g_rendered.fetch_add(1, std::memory_order_relaxed);
        g_batch.release();
    }
    renderHrtfPending(hrtfOut, frames);
}

PushSourceRenderer::Status PushSourceRenderer::status() noexcept {
    Status out;
    out.blocksSubmitted = g_submitted.load(std::memory_order_relaxed);
    out.blocksRendered = g_rendered.load(std::memory_order_relaxed);
    out.blocksDropped = g_dropped.load(std::memory_order_relaxed);
    out.blocksSuppressed = g_suppressed.load(std::memory_order_relaxed);
    out.sourcesRetired = g_retired.load(std::memory_order_relaxed);
    out.sourceCapHits = g_capHits.load(std::memory_order_relaxed);
    out.enabled = g_running.load(std::memory_order_acquire);
    std::uint32_t live = 0;
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        for (const auto& slot : g_slots)
            if (slot.inUse && !slot.retired) ++live;
    }
    out.liveSources = live;
    return out;
}

} // namespace sprbedrock::audio
