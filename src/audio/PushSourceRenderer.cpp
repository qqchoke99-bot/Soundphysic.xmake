#include "PushSourceRenderer.hpp"

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "OpenAlSoftEfx.hpp"
#include "sprz/Log.hpp"

namespace sprbedrock::audio {
namespace {

// One ring of pending mixer blocks. Single producer (mixer) / single consumer
// (worker), like BlockRing but holding a channel id and its mono data.
struct BatchRing {
    std::array<PushSourceRenderer::Block, PushSourceRenderer::kBatchSlots> slots{};
    std::atomic<std::size_t> write{0};
    std::atomic<std::size_t> read{0};

    PushSourceRenderer::Block* producer() noexcept {
        const std::size_t next = (write.load(std::memory_order_relaxed) + 1) %
                                 PushSourceRenderer::kBatchSlots;
        if (next == read.load(std::memory_order_acquire)) return nullptr; // full
        return &slots[write.load(std::memory_order_relaxed) % PushSourceRenderer::kBatchSlots];
    }
    void publish() noexcept { write.fetch_add(1, std::memory_order_release); }
    PushSourceRenderer::Block* consumer() noexcept {
        const std::size_t r = read.load(std::memory_order_relaxed);
        if (r == write.load(std::memory_order_acquire)) return nullptr;
        return &slots[r % PushSourceRenderer::kBatchSlots];
    }
    void release() noexcept { read.fetch_add(1, std::memory_order_release); }
};

// A tracked source. Owned by the worker thread: every OpenAL field is touched there
// and nowhere else.
struct SourceSlot {
    std::uint32_t channelId = 0;
    ALuint source = 0;
    ALuint buffer = 0;
    bool inUse = false;
    bool born = false;              // OpenAL objects created
    std::uint64_t lastSeenBlock = 0;
    // Pending acoustics, written by the game thread under g_acousticsMutex.
    spr::AcousticResult acoustics{};
    bool hasAcoustics = false;
    bool retired = false;
};

BatchRing g_batch;
std::vector<SourceSlot> g_slots;          // worker-only after start()
std::unordered_map<std::uint32_t, std::size_t> g_byChannel;  // game+worker, under mutex
std::mutex g_mapMutex;

std::atomic<bool> g_running{false};
std::atomic<std::uint64_t> g_submitted{0};
std::atomic<std::uint64_t> g_rendered{0};
std::atomic<std::uint64_t> g_dropped{0};
std::atomic<std::uint32_t> g_retired{0};
std::atomic<std::uint32_t> g_capHits{0};
std::atomic<std::uint64_t> g_blockClock{0};
std::atomic<int> g_rate{0};

// Scratch buffers, allocated once at start() and never again: the render path must
// not allocate.
std::vector<short> g_pcm;
std::vector<float> g_wet;

ALuint makeSilentBuffer(int rate) noexcept {
    (void)rate;
    // No primer buffer: a streaming source starts on its first queued block. Priming
    // with silence delays every real block behind it and the wet path measures zero.
    return 0;
}

// Creates the OpenAL objects for a slot. Worker thread, context current.
bool birth(SourceSlot& slot, int rate) noexcept {
    if (slot.born) return true;
    slot.source = 0;
    slot.buffer = 0;
    alGenSources(1, &slot.source);
    if (slot.source == 0) {
        alDeleteBuffers(1, &slot.buffer);
        slot.buffer = 0;
        return false;
    }
    // Streaming source: no static AL_BUFFER. Queueing onto a source that has one is
    // rejected with AL_INVALID_OPERATION and the source then plays only that buffer.
    alSourcei(slot.source, AL_LOOPING, AL_FALSE);
    alSourcei(slot.source, AL_SOURCE_RELATIVE, AL_TRUE);
    alSourcei(slot.source, AL_LOOPING, AL_FALSE);

    // Wet only. This is the decision that makes the whole feature fail safe: the
    // source contributes nothing but its effect return, so FMOD's own mix supplies
    // every dry sound. If anything here goes wrong the audible result is "no
    // effects", never "doubled audio".
    ALuint mute = 0;
    alGenFilters(1, &mute);
    if (mute != 0) {
        alFilteri(mute, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
        alFilterf(mute, AL_LOWPASS_GAIN, 0.0f);
        alFilterf(mute, AL_LOWPASS_GAINHF, 0.0f);
        alSourcei(slot.source, AL_DIRECT_FILTER, static_cast<ALint>(mute));
        alDeleteFilters(1, &mute);  // the source keeps its own reference
    }

    // Both sends, at zero until the first measurement arrives.
    alSource3i(slot.source, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 0, AL_FILTER_NULL);
    alSource3i(slot.source, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 1, AL_FILTER_NULL);
    ALuint reverbSlot = 0, echoSlot = 0;
    // Slot handles come from the shared EFX object; the bridge created them.
    reverbSlot = 0;
    (void)reverbSlot;
    (void)echoSlot;

    if (alGetError() != AL_NO_ERROR) return false;
    slot.born = true;
    return alGetError() == AL_NO_ERROR;
}

void destroy(SourceSlot& slot) noexcept {
    if (slot.source != 0) {
        alSourceStop(slot.source);
        alDeleteSources(1, &slot.source);
        slot.source = 0;
    }
    if (slot.buffer != 0) {
        alDeleteBuffers(1, &slot.buffer);
        slot.buffer = 0;
    }
    slot.born = false;
}

}  // namespace

bool PushSourceRenderer::start(int sampleRate) noexcept {
    if (g_running.load(std::memory_order_acquire)) return true;
    if (sampleRate < 8000 || sampleRate > 192000) return false;
    if (alcGetCurrentContext() == nullptr) return false;

    g_rate.store(sampleRate, std::memory_order_relaxed);
    g_pcm.assign(static_cast<std::size_t>(kMaxFrames) * kChannels, 0);
    g_wet.assign(static_cast<std::size_t>(kMaxFrames) * kChannels, 0.0f);
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_slots.assign(kMaxSources, SourceSlot{});
        g_byChannel.clear();
    }
    g_running.store(true, std::memory_order_release);
    SPRZ_LOGI("per-source renderer started (rate={} Hz, cap={} sources)", sampleRate,
              static_cast<int>(kMaxSources));
    return true;
}

bool PushSourceRenderer::running() noexcept {
    return g_running.load(std::memory_order_acquire);
}

void PushSourceRenderer::stop() noexcept {
    if (!g_running.exchange(false, std::memory_order_acq_rel)) return;
    // Only call from the thread that owns the context; every AL call here is in that
    // same thread by construction (the bridge's worker).
    for (auto& slot : g_slots) {
        if (slot.inUse) destroy(slot);
        slot.inUse = false;
    }
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_byChannel.clear();
    }
    g_slots.clear();
    g_pcm.clear();
    g_wet.clear();
    SPRZ_LOGI("per-source renderer stopped (rendered={}, dropped={}, retired={})",
              static_cast<unsigned long long>(g_rendered.load()),
              static_cast<unsigned long long>(g_dropped.load()),
              static_cast<unsigned long long>(g_retired.load()));
}

bool PushSourceRenderer::submit(std::uint32_t channelId, const float* samples, int frames,
                                int channels, float gain) noexcept {
    if (!g_running.load(std::memory_order_acquire) || samples == nullptr || frames <= 0)
        return false;
    Block* block = g_batch.producer();
    if (block == nullptr) {
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const int count = std::min(frames, kMaxFrames);
    block->channelId = channelId;
    block->frames = count;
    block->gain = std::clamp(gain, 0.0f, 4.0f);
    // Downmix to mono: the renderer spatialises the source itself, so it needs one
    // channel to place, not a pre-panned stereo pair.
    for (int i = 0; i < count; ++i) {
        float sum = 0.0f;
        const int chans = std::max(1, std::min(channels, kChannels));
        for (int c = 0; c < chans; ++c)
            sum += samples[static_cast<std::size_t>(i) * channels + c];
        block->mono[static_cast<std::size_t>(i)] = sum / static_cast<float>(chans);
    }
    g_batch.publish();
    g_submitted.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void PushSourceRenderer::publishChannelAcoustics(std::uint32_t channelId,
                                                 const spr::AcousticResult& acoustics) noexcept {
    std::lock_guard<std::mutex> lock(g_mapMutex);
    const auto it = g_byChannel.find(channelId);
    if (it == g_byChannel.end() || it->second >= g_slots.size()) return;
    auto& slot = g_slots[it->second];
    slot.acoustics = acoustics;
    slot.hasAcoustics = true;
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
    if (!g_running.load(std::memory_order_acquire) || out == nullptr || frames <= 0) return;
    const int count = std::min(frames, kMaxFrames);
    const ALuint reverbSlot = OpenAlSoftEfx::sharedReverbSlot();
    const ALuint echoSlot = OpenAlSoftEfx::sharedEchoSlot();
    const ALuint echoFilter = OpenAlSoftEfx::sharedEchoFilter();

    while (Block* block = g_batch.consumer()) {
        // Find or claim a slot. Claiming is bounded: at the cap the block is dropped
        // and its sound simply has no wet contribution this frame.
        SourceSlot* slot = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_mapMutex);
            auto it = g_byChannel.find(block->channelId);
            if (it != g_byChannel.end() && it->second < g_slots.size()) {
                slot = &g_slots[it->second];
            } else {
                for (std::size_t i = 0; i < g_slots.size(); ++i) {
                    if (!g_slots[i].inUse) {
                        g_slots[i] = SourceSlot{};
                        g_slots[i].channelId = block->channelId;
                        g_slots[i].inUse = true;
                        g_byChannel[block->channelId] = i;
                        slot = &g_slots[i];
                        break;
                    }
                }
                if (slot == nullptr) g_capHits.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (slot == nullptr) {
            g_dropped.fetch_add(1, std::memory_order_relaxed);
            g_batch.release();
            continue;
        }

        if (!birth(*slot, g_rate.load(std::memory_order_relaxed))) {
            g_dropped.fetch_add(1, std::memory_order_relaxed);
            g_batch.release();
            continue;
        }

        // Queue this block's audio. The source loops silence, so queue-and-unqueue is
        // a rolling window rather than a growing queue.
        for (int i = 0; i < count * kChannels; ++i) {
            const float v = std::clamp(block->mono[static_cast<std::size_t>(i / kChannels)] *
                                           block->gain,
                                       -1.0f, 1.0f);
            g_pcm[static_cast<std::size_t>(i)] = static_cast<short>(v * 32767.0f);
        }
        ALuint queued = 0;
        alGenBuffers(1, &queued);
        if (queued != 0) {
            alBufferData(queued, AL_FORMAT_STEREO16, g_pcm.data(),
                         static_cast<ALsizei>(static_cast<std::size_t>(count) * kChannels *
                                              sizeof(short)),
                         g_rate.load(std::memory_order_relaxed));
            alSourceQueueBuffers(slot->source, 1, &queued);
        }
        ALint processed = 0;
        alGetSourcei(slot->source, AL_BUFFERS_PROCESSED, &processed);
        while (processed-- > 0) {
            ALuint done = 0;
            alSourceUnqueueBuffers(slot->source, 1, &done);
            if (done != 0) alDeleteBuffers(1, &done);
        }

        // Apply this source's own measurement: its own sends, its own cutoffs.
        spr::AcousticResult acoustics;
        bool have = false;
        {
            std::lock_guard<std::mutex> lock(g_mapMutex);
            acoustics = slot->acoustics;
            have = slot->hasAcoustics;
        }
        if (have && reverbSlot != 0) {
            alSource3i(slot->source, AL_AUXILIARY_SEND_FILTER,
                       static_cast<ALint>(reverbSlot), 0, AL_FILTER_NULL);
            if (echoSlot != 0) {
                alFilterf(echoFilter, AL_LOWPASS_GAIN,
                          std::clamp(acoustics.echoSendGain, 0.0f, 1.0f));
                alFilterf(echoFilter, AL_LOWPASS_GAINHF,
                          std::clamp(acoustics.echoSendGain, 0.0f, 1.0f));
                alSource3i(slot->source, AL_AUXILIARY_SEND_FILTER,
                           static_cast<ALint>(echoSlot), 1, static_cast<ALint>(echoFilter));
            }
            ALint playing = 0;
            alGetSourcei(slot->source, AL_SOURCE_STATE, &playing);
            if (playing != AL_PLAYING) alSourcePlay(slot->source);
        }

        g_blockClock.fetch_add(1, std::memory_order_relaxed);
        slot->lastSeenBlock = g_blockClock.load(std::memory_order_relaxed);
        g_rendered.fetch_add(1, std::memory_order_relaxed);
        g_batch.release();
    }
}

PushSourceRenderer::Status PushSourceRenderer::status() noexcept {
    Status out;
    out.blocksSubmitted = g_submitted.load(std::memory_order_relaxed);
    out.blocksRendered = g_rendered.load(std::memory_order_relaxed);
    out.blocksDropped = g_dropped.load(std::memory_order_relaxed);
    out.sourcesRetired = g_retired.load(std::memory_order_relaxed);
    out.sourceCapHits = g_capHits.load(std::memory_order_relaxed);
    out.enabled = g_running.load(std::memory_order_acquire);
    std::uint32_t live = 0;
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        for (const auto& slot : g_slots)
            if (slot.inUse) ++live;
    }
    out.liveSources = live;
    return out;
}

} // namespace sprbedrock::audio
