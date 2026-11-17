#include "audio/FmodSourceOcclusion.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <mutex>

#include "audio/FmodDspAbi.hpp"
#include "spzr/Log.hpp"

namespace sprbedrock::audio {
namespace {

using fmodabi::DspDescription;
using fmodabi::DspState;
using Result = fmodabi::Result;

constexpr std::size_t kMaxSources = 32;
constexpr std::uint32_t kPluginSdkVersion = 110;
// Ramp time for gain/cutoff transitions. A per-sample step of 0.002 was audible
// as a slow slide inside a 512-frame block; a fixed time constant is clickless
// and converges regardless of block size.
constexpr float kRampSeconds = 0.080f;

using CreateDspFn = Result (*)(void* system, const DspDescription*, void** out);
using AddDspFn = Result (*)(void* channelControl, int index, void* dsp);
using RemoveDspFn = Result (*)(void* channelControl, void* dsp);
using ReleaseDspFn = Result (*)(void* dsp);
using LockDspFn = Result (*)(void* system);
using UnlockDspFn = Result (*)(void* system);
using IsPlayingFn = Result (*)(void* channelControl, bool* isPlaying);
using GetPausedFn = Result (*)(void* channelControl, bool* paused);
using GetSoftwareFormatFn = Result (*)(void* system, int* sampleRate, int* speakerMode, int* numRaw);

// FMOD exports these as C++ members; dlsym needs the mangled names.
constexpr const char* kCreateDspSym = "_ZN4FMOD6System9createDSPEPK20FMOD_DSP_DESCRIPTIONPPNS_3DSPE";
constexpr const char* kAddDspSym = "_ZN4FMOD14ChannelControl6addDSPEiPNS_3DSPE";
constexpr const char* kRemoveDspSym = "_ZN4FMOD14ChannelControl9removeDSPEPNS_3DSPE";
constexpr const char* kReleaseDspSym = "_ZN4FMOD3DSP7releaseEv";
constexpr const char* kLockSym = "_ZN4FMOD6System7lockDSPEv";
constexpr const char* kUnlockSym = "_ZN4FMOD6System9unlockDSPEv";
constexpr const char* kIsPlayingSym = "_ZN4FMOD14ChannelControl9isPlayingEPb";
constexpr const char* kGetPausedSym = "_ZN4FMOD14ChannelControl9getPausedEPb";
constexpr const char* kGetFormatSym = "_ZN4FMOD6System17getSoftwareFormatEPiP16FMOD_SPEAKERMODES1_";

struct Slot {
    Slot() = default;
    Slot(const Slot&) = delete;
    Slot& operator=(const Slot&) = delete;

    void reset() noexcept {
        channel = nullptr;
        dsp = nullptr;
        sourceX.store(0.0f, std::memory_order_relaxed);
        sourceY.store(0.0f, std::memory_order_relaxed);
        sourceZ.store(0.0f, std::memory_order_relaxed);
        hasPosition.store(false, std::memory_order_release);
        targetGain.store(1.0f, std::memory_order_release);
        targetCutoff.store(1.0f, std::memory_order_release);
        currentGain = 1.0f;
        currentCutoff = 1.0f;
        sampleRate = 48000;
        filterState[0] = 0.0f;
        filterState[1] = 0.0f;
    }

    void* channel{nullptr};
    void* dsp{nullptr};
    std::atomic<float> sourceX{0.0f}, sourceY{0.0f}, sourceZ{0.0f};
    std::atomic<bool> hasPosition{false};
    std::atomic<float> targetGain{1.0f};
    std::atomic<float> targetCutoff{1.0f};
    float currentGain{1.0f};
    float currentCutoff{1.0f};
    int sampleRate{48000};
    float filterState[2]{0.0f, 0.0f}; // independent L/R one-pole lowpass state, mixer thread only
};

std::mutex g_mutex;
std::array<Slot, kMaxSources> g_slots{};
// FMOD calls the plugin's create() once per DSP instance and asks it to fill
// DspState::pluginData, which is what every later read() receives back. The slot is
// known at attach time, so it is handed over through this staging pointer.
Slot* g_pendingSlot = nullptr;
std::atomic<float> g_listenerX{0.0f}, g_listenerY{0.0f}, g_listenerZ{0.0f};
std::atomic<std::uint64_t> g_processed{0};
std::atomic<std::uint64_t> g_evaluated{0};
std::atomic<float> g_lastGain{1.0f};
std::atomic<float> g_lastCutoff{1.0f};

void* g_system = nullptr;
CreateDspFn g_createDsp = nullptr;
AddDspFn g_addDsp = nullptr;
RemoveDspFn g_removeDsp = nullptr;
ReleaseDspFn g_releaseDsp = nullptr;
LockDspFn g_lockDsp = nullptr;
UnlockDspFn g_unlockDsp = nullptr;
IsPlayingFn g_isPlaying = nullptr;
GetPausedFn g_getPaused = nullptr;
GetSoftwareFormatFn g_getFormat = nullptr;
int g_systemSampleRate = 48000;
bool g_warnedFull = false;
std::uint32_t g_attachLogCount = 0;

// DSP read callback: runs on FMOD's mixer thread. No allocation, no locks, no
// world access, no logging.
Result readCallback(DspState* state, float* in, float* out, unsigned int frames,
                    int channels, int* outChannels) noexcept {
    if (out == nullptr || channels <= 0) return 1;
    if (outChannels != nullptr) *outChannels = channels;
    if (frames == 0) return 0;
    // FMOD normally passes the same buffer for in/out, but the host harness passes
    // separate ones. Normalise both cases: `out` always starts as a true copy of the
    // input, so the flat pass-through path below cannot leave stale audio behind.
    const std::size_t sampleCount = static_cast<std::size_t>(frames) * static_cast<std::size_t>(channels);
    if (in != nullptr && in != out) std::memmove(out, in, sampleCount * sizeof(float));
    const float* src = out;
    auto* slot = (state != nullptr) ? static_cast<Slot*>(state->pluginData) : nullptr;
    if (slot == nullptr) return 0; // pass-through
    // Never trust the pointer arithmetic below without a bounds check.
    if (slot < g_slots.data() || slot >= g_slots.data() + kMaxSources) return 0;
    const std::size_t slotIndex = static_cast<std::size_t>(slot - g_slots.data());

    const float targetGain = slot->targetGain.load(std::memory_order_acquire);
    const float targetCutoff = slot->targetCutoff.load(std::memory_order_acquire);
    // True pass-through is only valid when the steady state actually is unity gain
    // with an open filter. Skipping the work merely because current == target left
    // fully occluded sources playing at full volume.
    const bool atUnity = std::abs(targetGain - 1.0f) < 1.0e-4f &&
                         std::abs(targetCutoff - 1.0f) < 1.0e-4f;
    if (atUnity && std::abs(slot->currentGain - 1.0f) < 1.0e-4f &&
        std::abs(slot->currentCutoff - 1.0f) < 1.0e-4f) {
        slot->currentGain = 1.0f;
        slot->currentCutoff = 1.0f;
        g_processed.fetch_add(1, std::memory_order_relaxed);
        return 0; // genuine dry pass-through
    }
    // Settled at a value other than unity: apply it directly, no ramp needed.
    const bool settled = std::abs(targetGain - slot->currentGain) < 1.0e-4f &&
                         std::abs(targetCutoff - slot->currentCutoff) < 1.0e-4f;
    if (settled && std::abs(targetCutoff - 1.0f) < 1.0e-4f) {
        for (std::size_t i = 0; i < sampleCount; ++i) out[i] *= targetGain;
        slot->currentGain = targetGain;
        slot->currentCutoff = targetCutoff;
        g_lastGain.store(targetGain, std::memory_order_relaxed);
        g_lastCutoff.store(targetCutoff, std::memory_order_relaxed);
        g_processed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    const float sr = static_cast<float>(slot->sampleRate > 0 ? slot->sampleRate : 48000);
    const float blockSeconds = static_cast<float>(frames) / sr;
    const float rate = (blockSeconds > 0.0f) ? std::min(1.0f, kRampSeconds / blockSeconds) : 1.0f;
    const float gainStart = slot->currentGain;
    const float cutoffStart = slot->currentCutoff;

    // One-pole coefficient from the target cutoff; stable for any value in range.
    const float cutoffHz = std::clamp(targetCutoff, 0.02f, 1.0f) * 20000.0f;
    const float omega = 2.0f * 3.14159265f * std::min(cutoffHz, sr * 0.45f) / sr;
    const float a = std::clamp(omega / (1.0f + omega), 0.0f, 1.0f);

    for (unsigned int f = 0; f < frames; ++f) {
        const float t = static_cast<float>(f) / static_cast<float>(frames);
        const float gain = gainStart + (targetGain - gainStart) * t * rate;
        const float cutoff = cutoffStart + (targetCutoff - cutoffStart) * t * rate;
        // Cutoff blends filtered and dry signal, so a fully open filter is
        // bit-exact pass-through.
        const float w = std::clamp(cutoff, 0.0f, 1.0f);
        for (int c = 0; c < channels && c < 2; ++c) {
            const std::size_t index = static_cast<std::size_t>(f) * channels + c;
            const float dry = src[index];
            slot->filterState[c] += a * (dry - slot->filterState[c]);
            out[index] = (dry + (slot->filterState[c] - dry) * (1.0f - w)) * gain;
        }
        for (int c = 2; c < channels; ++c)
            out[static_cast<std::size_t>(f) * channels + c] *= gain;
    }

    slot->currentGain = targetGain;
    slot->currentCutoff = targetCutoff;
    g_lastGain.store(targetGain, std::memory_order_relaxed);
    g_lastCutoff.store(targetCutoff, std::memory_order_relaxed);
    g_processed.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

Result createCallback(DspState* state) noexcept {
    if (state == nullptr) return 1;
    // Publish the owning slot so read() can find its per-source state. Leaving this
    // null made read() pass everything through; publishing garbage crashed.
    state->pluginData = g_pendingSlot;
    return 0;
}

bool resolveFmod() noexcept {
    void* library = dlopen("libfmod.so", RTLD_NOW | RTLD_NOLOAD);
    if (library == nullptr) return false;
    g_createDsp = reinterpret_cast<CreateDspFn>(dlsym(library, kCreateDspSym));
    g_addDsp = reinterpret_cast<AddDspFn>(dlsym(library, kAddDspSym));
    g_removeDsp = reinterpret_cast<RemoveDspFn>(dlsym(library, kRemoveDspSym));
    g_releaseDsp = reinterpret_cast<ReleaseDspFn>(dlsym(library, kReleaseDspSym));
    g_lockDsp = reinterpret_cast<LockDspFn>(dlsym(library, kLockSym));
    g_unlockDsp = reinterpret_cast<UnlockDspFn>(dlsym(library, kUnlockSym));
    g_isPlaying = reinterpret_cast<IsPlayingFn>(dlsym(library, kIsPlayingSym));
    g_getPaused = reinterpret_cast<GetPausedFn>(dlsym(library, kGetPausedSym));
    g_getFormat = reinterpret_cast<GetSoftwareFormatFn>(dlsym(library, kGetFormatSym));
    dlclose(library); // symbols stay valid while libfmod.so remains loaded
    return g_createDsp != nullptr && g_addDsp != nullptr;
}

// Reap finished one-shot FMOD channels so source occlusion slots recycle cleanly
// instead of staying saturated at 32/32 after the first burst of sounds. Caller holds
// g_mutex. When g_isPlaying is null (host mock tests), leaves all slots intact.
void reapFinishedLocked() noexcept {
    if (g_isPlaying == nullptr || g_system == nullptr) return;
    for (Slot& slot : g_slots) {
        if (slot.channel == nullptr) continue;
        bool playing = false;
        const Result playRes = g_isPlaying(slot.channel, &playing);
        if (playRes == 0 && playing) continue;
        // FMOD returns FMOD_ERR_INVALID_HANDLE / FMOD_ERR_CHANNEL_STOLEN (non-zero)
        // or playing == false once a channel finishes; check paused before reaping
        // newly spawned paused channels (playSound(..., paused=true)).
        if (playRes == 0 && g_getPaused != nullptr) {
            bool paused = false;
            if (g_getPaused(slot.channel, &paused) == 0 && paused) continue;
        }
        if (g_lockDsp != nullptr) g_lockDsp(g_system);
        // Only call removeDSP if the channel handle was still valid (playRes == 0).
        if (playRes == 0 && slot.dsp != nullptr && g_removeDsp != nullptr) {
            g_removeDsp(slot.channel, slot.dsp);
        }
        if (slot.dsp != nullptr && g_releaseDsp != nullptr) {
            g_releaseDsp(slot.dsp);
        }
        if (g_unlockDsp != nullptr) g_unlockDsp(g_system);
        slot.reset();
    }
}

std::size_t slotFor(void* channel) noexcept {
    for (std::size_t i = 0; i < kMaxSources; ++i)
        if (g_slots[i].channel == channel) return i;
    return kMaxSources;
}

DspDescription makeDescription() noexcept {
    DspDescription description{};
    description.pluginSdkVersion = kPluginSdkVersion;
    std::strncpy(description.name, "SPZR Source Occlusion", 31);
    description.version = 1;
    description.numInputBuffers = 1;
    description.numOutputBuffers = 1;
    description.create = &createCallback;
    description.read = &readCallback;
    return description;
}

} // namespace

bool FmodSourceOcclusion::attach(void* fmodSystem, void* channel) noexcept {
    if (fmodSystem == nullptr || channel == nullptr) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (slotFor(channel) != kMaxSources) return true;
    if (g_system != fmodSystem) {
        g_system = fmodSystem;
        if (!resolveFmod()) {
            SPZR_LOGW("source occlusion: FMOD DSP exports unresolved");
            return false;
        }
        int sr = 0;
        int sm = 0;
        int raw = 0;
        if (g_getFormat != nullptr && g_getFormat(fmodSystem, &sr, &sm, &raw) == 0 &&
            sr >= 8000 && sr <= 192000) {
            g_systemSampleRate = sr;
        } else {
            g_systemSampleRate = 48000;
        }
    }

    reapFinishedLocked();

    std::size_t index = kMaxSources;
    for (std::size_t i = 0; i < kMaxSources; ++i) {
        if (g_slots[i].channel == nullptr) {
            index = i;
            break;
        }
    }
    if (index == kMaxSources) {
        if (!g_warnedFull) {
            g_warnedFull = true;
            SPZR_LOGW("source occlusion: all {} active source slots in use (further notices suppressed)",
                      kMaxSources);
        }
        return false;
    }

    // FMOD may retain the description pointer for as long as this DSP exists.
    static const DspDescription description = makeDescription();
    void* dsp = nullptr;
    // FMOD requires the DSP graph to be locked around structural changes while the
    // mixer is running.
    if (g_lockDsp != nullptr) g_lockDsp(fmodSystem);
    g_pendingSlot = &g_slots[index];
    const Result created = g_createDsp(fmodSystem, &description, &dsp);
    Result added = -1;
    if (created == 0 && dsp != nullptr) {
        // Fill the slot *before* addDSP: from that call onward FMOD may run the read
        // callback on the mixer thread, and a reset() afterwards would race with it
        // (and would wipe the channel it just matched on).
        Slot& slot = g_slots[index];
        slot.reset();
        slot.sampleRate = g_systemSampleRate;
        slot.channel = channel;
        slot.dsp = dsp;
        added = g_addDsp(channel, -1, dsp);
    }
    g_pendingSlot = nullptr;
    if (g_unlockDsp != nullptr) g_unlockDsp(fmodSystem);

    if (created != 0 || added != 0 || dsp == nullptr) {
        // Clear the provisionally populated slot BEFORE releasing `dsp` so no stale
        // channel/dsp pointer lingers for reapFinishedLocked().
        g_slots[index].reset();
        if (dsp != nullptr && g_releaseDsp != nullptr) g_releaseDsp(dsp);
        // FMOD_ERR_CHANNEL_STOLEN (11) and FMOD_ERR_INVALID_HANDLE (30) happen
        // benignly when an ultra-short one-shot sound finishes between playSound and
        // the next game tick; suppress log noise for those two normal lifecycle codes.
        constexpr Result kFmodErrChannelStolen = 11;
        constexpr Result kFmodErrInvalidHandle = 30;
        if (created != 0 ||
            (added != kFmodErrChannelStolen && added != kFmodErrInvalidHandle)) {
            SPZR_LOGW("source occlusion: attach failed (create={}, add={})", created, added);
        }
        return false;
    }
    if (g_attachLogCount < 4) {
        ++g_attachLogCount;
        SPZR_LOGI("source occlusion: DSP attached to channel (rate={} Hz)", g_systemSampleRate);
    }
    return true;
}

void FmodSourceOcclusion::detach(void* channel) noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    const std::size_t index = slotFor(channel);
    if (index == kMaxSources) return;
    Slot& slot = g_slots[index];
    if (g_lockDsp != nullptr && g_system != nullptr) g_lockDsp(g_system);
    if (slot.dsp != nullptr && g_removeDsp != nullptr) g_removeDsp(channel, slot.dsp);
    if (slot.dsp != nullptr && g_releaseDsp != nullptr) g_releaseDsp(slot.dsp);
    if (g_unlockDsp != nullptr && g_system != nullptr) g_unlockDsp(g_system);
    slot.reset();
}

void FmodSourceOcclusion::stop() noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (Slot& slot : g_slots) {
        if (slot.channel == nullptr) continue;
        if (g_lockDsp != nullptr && g_system != nullptr) g_lockDsp(g_system);
        if (slot.dsp != nullptr && g_removeDsp != nullptr) g_removeDsp(slot.channel, slot.dsp);
        if (slot.dsp != nullptr && g_releaseDsp != nullptr) g_releaseDsp(slot.dsp);
        if (g_unlockDsp != nullptr && g_system != nullptr) g_unlockDsp(g_system);
        slot.reset();
    }
    // Preserve monotonic g_evaluated (matching g_processed) for unload diagnostics.
    g_lastGain.store(1.0f, std::memory_order_relaxed);
    g_lastCutoff.store(1.0f, std::memory_order_relaxed);
    g_warnedFull = false;
    g_attachLogCount = 0;
}

void FmodSourceOcclusion::setListenerPosition(spr::Vec3 position) noexcept {
    g_listenerX.store(static_cast<float>(position.x), std::memory_order_relaxed);
    g_listenerY.store(static_cast<float>(position.y), std::memory_order_relaxed);
    g_listenerZ.store(static_cast<float>(position.z), std::memory_order_relaxed);
}

void FmodSourceOcclusion::setSourcePosition(void* channel, spr::Vec3 position) noexcept {
    if (channel == nullptr) return;
    if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z))
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    const std::size_t index = slotFor(channel);
    if (index == kMaxSources) return;
    Slot& slot = g_slots[index];
    slot.sourceX.store(static_cast<float>(position.x), std::memory_order_relaxed);
    slot.sourceY.store(static_cast<float>(position.y), std::memory_order_relaxed);
    slot.sourceZ.store(static_cast<float>(position.z), std::memory_order_relaxed);
    slot.hasPosition.store(true, std::memory_order_release);
}

bool FmodSourceOcclusion::adoptChannel(void* fmodSystem, void* channel) noexcept {
    if (fmodSystem == nullptr || channel == nullptr) return false;
    return attach(fmodSystem, channel);
}

void FmodSourceOcclusion::update(const spr::IBlockWorld& world,
                                 const spr::SoundPhysicsConfig& config) noexcept {
    if (!config.enabled) return;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        reapFinishedLocked();
    }
    const spr::Vec3 listener{static_cast<double>(g_listenerX.load(std::memory_order_relaxed)),
                             static_cast<double>(g_listenerY.load(std::memory_order_relaxed)),
                             static_cast<double>(g_listenerZ.load(std::memory_order_relaxed))};

    struct PendingEval {
        std::size_t slotIndex{0};
        spr::Vec3 source{};
    };
    std::array<PendingEval, kMaxSources> work{};
    std::size_t workCount = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (std::size_t i = 0; i < kMaxSources; ++i) {
            Slot& slot = g_slots[i];
            if (slot.channel == nullptr) continue;
            if (!slot.hasPosition.load(std::memory_order_acquire)) continue;
            work[workCount++] = PendingEval{
                i,
                {static_cast<double>(slot.sourceX.load(std::memory_order_relaxed)),
                 static_cast<double>(slot.sourceY.load(std::memory_order_relaxed)),
                 static_cast<double>(slot.sourceZ.load(std::memory_order_relaxed))}};
        }
    }

    for (std::size_t w = 0; w < workCount; ++w) {
        Slot& slot = g_slots[work[w].slotIndex];
        spr::SoundInput input;
        input.listener = listener;
        input.source = work[w].source;
        input.sourceMaxDistance = static_cast<float>(config.maxSoundProcessingDistance);
        // Full environment evaluation is expensive (32 rays x 4 bounces by default)
        // and runs on the game thread for every source. Occlusion only needs the
        // direct-path answer, so it is evaluated with the bounce budget cut to zero.
        spr::SoundPhysicsConfig occlusionConfig = config;
        occlusionConfig.environmentEvaluationRayBounces = 0;
        occlusionConfig.environmentEvaluationRayCount =
            std::min(config.environmentEvaluationRayCount, config.maxOcclusionRays);
        occlusionConfig.evaluateAmbientSounds = false;
        const spr::AcousticResult result =
            spr::AcousticEvaluator::evaluate(world, occlusionConfig, input);
        if (!result.evaluated) continue;

        // directGain already carries the occlusionVolume preset (0 = fully
        // blocked), so no extra floor is applied here.
        slot.targetGain.store(std::clamp(result.directGain, 0.0f, 1.0f), std::memory_order_release);
        slot.targetCutoff.store(config.occlusionLowpass
                                    ? std::clamp(result.directCutoff, 0.02f, 1.0f)
                                    : 1.0f,
                                std::memory_order_release);
        g_evaluated.fetch_add(1, std::memory_order_relaxed);
    }
}

FmodSourceOcclusionStatus FmodSourceOcclusion::status() noexcept {
    FmodSourceOcclusionStatus out;
    for (const Slot& slot : g_slots)
        if (slot.channel != nullptr) ++out.attachedSources;
    out.processedBlocks = g_processed.load(std::memory_order_relaxed);
    out.evaluatedSources = g_evaluated.load(std::memory_order_relaxed);
    out.lastGain = g_lastGain.load(std::memory_order_relaxed);
    out.lastCutoff = g_lastCutoff.load(std::memory_order_relaxed);
    return out;
}

} // namespace sprbedrock::audio
