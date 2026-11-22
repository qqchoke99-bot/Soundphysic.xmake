#include "PushSourceRenderer.hpp"

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>
#include <AL/efx.h>

#include <algorithm>
#include <cmath>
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
    bool inUse = false;
    bool born = false;
    std::uint64_t lastSeenBlock = 0;
    spr::AcousticResult acoustics{};
    bool hasAcoustics = false;
    float hrtfX = 0.0f, hrtfY = 0.0f, hrtfZ = 0.0f;
    bool hasHrtfPosition = false;
    bool retired = false;
};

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

std::vector<short> g_pcm;
std::vector<ALuint> g_freeBuffers;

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
    slot.born = false;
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
    return true;
}

void silenceSlotSends(SourceSlot& slot, ALuint reverbSlot, ALuint echoSlot) noexcept {
    if (!slot.born || slot.source == 0) return;
    if (slot.reverbFilter != 0) {
        alFilterf(slot.reverbFilter, AL_LOWPASS_GAIN, 0.0f);
        alFilterf(slot.reverbFilter, AL_LOWPASS_GAINHF, 1.0f);
        if (reverbSlot != 0)
            alSource3i(slot.source, AL_AUXILIARY_SEND_FILTER,
                       static_cast<ALint>(reverbSlot), 0, static_cast<ALint>(slot.reverbFilter));
    }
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
            destroy(slot);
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
                                                   float x, float y,
                                                   float z) noexcept {
    if (!g_running.load(std::memory_order_acquire) || channelId == 0 ||
        !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_mapMutex);
    SourceSlot* slot = claimOrFindLocked(channelId);
    if (slot == nullptr) return false;
    slot->hrtfX = std::clamp(x, -1.0e7f, 1.0e7f);
    slot->hrtfY = std::clamp(y, -1.0e7f, 1.0e7f);
    slot->hrtfZ = std::clamp(z, -1.0e7f, 1.0e7f);
    slot->hasHrtfPosition = true;
    return true;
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
                                   float reverbScale) noexcept {
    if (!g_running.load(std::memory_order_acquire) || out == nullptr || frames <= 0) return;
    const ALuint reverbSlot = OpenAlSoftEfx::sharedReverbSlot();
    const ALuint echoSlot = OpenAlSoftEfx::sharedEchoSlot();

    // Gate closed: drain every pending source block so the mixer ring never backs up,
    // mute every per-source send filter so zero new signal reaches the shared EFX
    // slots, and leave any already-running effect tail untouched to decay naturally.
    if (!allowInput || (!reverbEnabled && !echoEnabled)) {
        while (g_batch.consumer() != nullptr) {
            g_suppressed.fetch_add(1, std::memory_order_relaxed);
            g_batch.release();
        }
        sweepRetiredAndFinished(reverbSlot, echoSlot, true);
        return;
    }

    sweepRetiredAndFinished(reverbSlot, echoSlot, false);

    const int maxFrames = std::min(frames, kMaxFrames);
    while (Block* block = g_batch.consumer()) {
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
            alFilterf(slot->reverbFilter, AL_LOWPASS_GAIN, revGain);
            alFilterf(slot->reverbFilter, AL_LOWPASS_GAINHF, revHf);
            alSource3i(slot->source, AL_AUXILIARY_SEND_FILTER,
                       static_cast<ALint>(reverbSlot), 0,
                       static_cast<ALint>(slot->reverbFilter));
        }
        if (echoSlot != 0) {
            alFilterf(slot->echoFilter, AL_LOWPASS_GAIN, echoGain);
            alFilterf(slot->echoFilter, AL_LOWPASS_GAINHF, echoHf);
            alSource3i(slot->source, AL_AUXILIARY_SEND_FILTER,
                       static_cast<ALint>(echoSlot), 1,
                       static_cast<ALint>(slot->echoFilter));
        }

        ALint playing = 0;
        alGetSourcei(slot->source, AL_SOURCE_STATE, &playing);
        if (playing != AL_PLAYING) alSourcePlay(slot->source);

        slot->lastSeenBlock = g_blockClock.fetch_add(1, std::memory_order_relaxed) + 1;
        g_rendered.fetch_add(1, std::memory_order_relaxed);
        g_batch.release();
    }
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
