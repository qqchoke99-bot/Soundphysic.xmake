#include "FmodChannelTap.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
#include <mutex>

#include "FmodDspAbi.hpp"
#include "FmodSourceTap.hpp"
#include "PushSourceRenderer.hpp"
#include "spzr/Log.hpp"

namespace sprbedrock::audio {
namespace {

using fmodabi::DspDescription;
using fmodabi::DspState;
using Result = fmodabi::Result;

constexpr std::uint32_t kPluginSdkVersion = 110;
constexpr std::size_t kMaxTaps = 48;

using CreateDspFn = Result (*)(void* system, const DspDescription*, void** out);
using AddDspFn = Result (*)(void* channelControl, int index, void* dsp);
using RemoveDspFn = Result (*)(void* channelControl, void* dsp);
using ReleaseDspFn = Result (*)(void* dsp);
using LockDspFn = Result (*)(void* system);
using UnlockDspFn = Result (*)(void* system);
using IsPlayingFn = Result (*)(void* channelControl, bool* isPlaying);
using GetPausedFn = Result (*)(void* channelControl, bool* paused);

constexpr const char* kCreateDspSym = "_ZN4FMOD6System9createDSPEPK20FMOD_DSP_DESCRIPTIONPPNS_3DSPE";
constexpr const char* kAddDspSym = "_ZN4FMOD14ChannelControl6addDSPEiPNS_3DSPE";
constexpr const char* kRemoveDspSym = "_ZN4FMOD14ChannelControl9removeDSPEPNS_3DSPE";
constexpr const char* kReleaseDspSym = "_ZN4FMOD3DSP7releaseEv";
constexpr const char* kLockSym = "_ZN4FMOD6System7lockDSPEv";
constexpr const char* kUnlockSym = "_ZN4FMOD6System9unlockDSPEv";
constexpr const char* kIsPlayingSym = "_ZN4FMOD14ChannelControl9isPlayingEPb";
constexpr const char* kGetPausedSym = "_ZN4FMOD14ChannelControl9getPausedEPb";

CreateDspFn g_createDsp = nullptr;
AddDspFn g_addDsp = nullptr;
RemoveDspFn g_removeDsp = nullptr;
ReleaseDspFn g_releaseDsp = nullptr;
LockDspFn g_lockDsp = nullptr;
UnlockDspFn g_unlockDsp = nullptr;
IsPlayingFn g_isPlaying = nullptr;
GetPausedFn g_getPaused = nullptr;
void* g_system = nullptr;

// A tap is identified by the channel it belongs to. The mixer callback reads only
// `channelId` and `active`, both set before addDSP makes the callback reachable.
struct Tap {
    std::uint32_t channelId = 0;
    std::atomic<void*> channel{nullptr};
    void* dsp = nullptr;
    std::atomic<bool> active{false};
};

std::array<Tap, kMaxTaps> g_taps{};
std::mutex g_mutex;
Tap* g_pendingTap = nullptr;

std::atomic<std::uint32_t> g_activeTaps{0};
std::atomic<std::uint64_t> g_callbacks{0};
std::atomic<std::uint64_t> g_ringFull{0};
std::atomic<std::uint64_t> g_attachFailures{0};
std::atomic<std::uint32_t> g_capHits{0};
std::atomic<std::uint64_t> g_lastActiveAudioNs{0};

// ~-60 dBFS peak gate so silent, out-of-earshot, or zero-padded 3D channels never
// report live streaming activity while pause/settings menus are open.
constexpr float kAudible3DPeakThreshold = 1.0e-3f;

Result readCallback(DspState* state, float* in, float* out, unsigned int frames,
                    int channels, int* outChannels) noexcept {
    if (out == nullptr || in == nullptr || channels <= 0) return 1;
    if (outChannels != nullptr) *outChannels = channels;
    // Full-block passthrough first, even when FMOD's mix block exceeds kMaxFrames
    // (e.g. 1024 frames on Android), so trailing dry frames are never left stale.
    const std::size_t nframes = static_cast<std::size_t>(frames);
    const std::size_t nchannels = static_cast<std::size_t>(channels);
    const std::size_t totalSamples = nframes * nchannels;
    if (nframes > 0 && out != in) {
        std::memmove(out, in, totalSamples * sizeof(float));
    }
    if (frames == 0 || state == nullptr || state->pluginData == nullptr) return 0;

    auto* tap = static_cast<Tap*>(state->pluginData);
    if (tap < g_taps.data() || tap >= g_taps.data() + kMaxTaps) return 0;
    if (!tap->active.load(std::memory_order_acquire)) return 0;

    // Detect genuine audible 3D stream output (e.g. an unpaused in-world music disc
    // or waterfall) with zero locks and zero allocation. 2D UI clicks, 2D menu/game
    // music, and paused singleplayer channels never reach this callback.
    bool audible = false;
    for (std::size_t i = 0; i < totalSamples; ++i) {
        const float s = in[i];
        if (std::isfinite(s) && std::abs(s) >= kAudible3DPeakThreshold) {
            audible = true;
            break;
        }
    }
    if (audible) {
        g_lastActiveAudioNs.store(FmodSourceTap::nowMonotonicNs(),
                                  std::memory_order_relaxed);
    }

    // No allocation, no locks, no logging: this is FMOD's mixer thread. submit()
    // copies into the renderer's pre-sized ring and returns immediately.
    const int cappedFrames = static_cast<int>(std::min<std::size_t>(
        nframes, static_cast<std::size_t>(sprbedrock::audio::PushSourceRenderer::kMaxFrames)));
    if (PushSourceRenderer::submit(tap->channelId, in, cappedFrames, channels, 1.0f)) {
        g_callbacks.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_ringFull.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

Result createCallback(DspState* state) noexcept {
    if (state == nullptr) return 1;
    state->pluginData = g_pendingTap;
    return 0;
}

DspDescription makeDescription() noexcept {
    DspDescription description{};
    description.pluginSdkVersion = kPluginSdkVersion;
    std::strncpy(description.name, "SPZR Channel Tap", 31);
    description.version = 1;
    description.numInputBuffers = 1;
    description.numOutputBuffers = 1;
    description.create = &createCallback;
    description.read = &readCallback;
    return description;
}

// dlsym against the already-loaded FMOD. RTLD_NOLOAD means this never loads a second
// copy: if the game has not loaded FMOD yet, resolution fails and the tap is skipped.
void* FmodChannelTapResolve(const char* symbol) noexcept {
    void* library = dlopen("libfmod.so", RTLD_NOW | RTLD_NOLOAD);
    if (library == nullptr) return nullptr;
    void* address = dlsym(library, symbol);
    dlclose(library);
    return address;
}

bool resolveFmod() noexcept {
    g_createDsp = reinterpret_cast<CreateDspFn>(FmodChannelTapResolve(kCreateDspSym));
    g_addDsp = reinterpret_cast<AddDspFn>(FmodChannelTapResolve(kAddDspSym));
    g_removeDsp = reinterpret_cast<RemoveDspFn>(FmodChannelTapResolve(kRemoveDspSym));
    g_releaseDsp = reinterpret_cast<ReleaseDspFn>(FmodChannelTapResolve(kReleaseDspSym));
    g_lockDsp = reinterpret_cast<LockDspFn>(FmodChannelTapResolve(kLockSym));
    g_unlockDsp = reinterpret_cast<UnlockDspFn>(FmodChannelTapResolve(kUnlockSym));
    g_isPlaying = reinterpret_cast<IsPlayingFn>(FmodChannelTapResolve(kIsPlayingSym));
    g_getPaused = reinterpret_cast<GetPausedFn>(FmodChannelTapResolve(kGetPausedSym));
    return g_createDsp != nullptr && g_addDsp != nullptr;
}

void retireTapLocked(Tap& tap, bool channelStillValid) noexcept {
    void* const ch = tap.channel.load(std::memory_order_relaxed);
    const std::uint32_t retiredId = tap.channelId;
    const bool wasActive = tap.active.load(std::memory_order_relaxed);
    if (g_lockDsp != nullptr && g_system != nullptr) g_lockDsp(g_system);
    tap.active.store(false, std::memory_order_release);
    if (channelStillValid && ch != nullptr && tap.dsp != nullptr && g_removeDsp != nullptr) {
        g_removeDsp(ch, tap.dsp);
    }
    if (tap.dsp != nullptr && g_releaseDsp != nullptr) {
        g_releaseDsp(tap.dsp);
    }
    tap.channel.store(nullptr, std::memory_order_release);
    tap.dsp = nullptr;
    tap.channelId = 0;
    if (g_unlockDsp != nullptr && g_system != nullptr) g_unlockDsp(g_system);
    if (wasActive && g_activeTaps.load(std::memory_order_relaxed) > 0) {
        g_activeTaps.fetch_sub(1, std::memory_order_relaxed);
    }
    if (retiredId != 0) PushSourceRenderer::retire(retiredId);
}

void reapFinishedTapsLocked() noexcept {
    if (g_isPlaying == nullptr || g_system == nullptr) return;
    for (auto& tap : g_taps) {
        void* const ch = tap.channel.load(std::memory_order_relaxed);
        if (!tap.active.load(std::memory_order_relaxed) || ch == nullptr) continue;
        bool playing = false;
        const Result playRes = g_isPlaying(ch, &playing);
        if (playRes == 0 && playing) continue;
        if (playRes == 0 && g_getPaused != nullptr) {
            bool paused = false;
            if (g_getPaused(ch, &paused) == 0 && paused) continue;
        }
        retireTapLocked(tap, playRes == 0);
    }
}

}  // namespace

std::uint32_t FmodChannelTap::attach(void* fmodSystem, void* channel,
                                     void* /*fmodDsp*/) noexcept {
    if (fmodSystem == nullptr || channel == nullptr) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_system != fmodSystem || g_createDsp == nullptr) {
        g_system = fmodSystem;
        if (!resolveFmod()) {
            g_attachFailures.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
    }
    reapFinishedTapsLocked();
    // The channel pointer is the identity: FMOD reuses Channel objects, so a stale
    // tap on the same pointer must be retired before a new one is attached.
    for (auto& tap : g_taps) {
        if (tap.channel.load(std::memory_order_relaxed) == channel &&
            tap.active.load(std::memory_order_relaxed)) {
            return tap.channelId;
        }
    }

    Tap* target = nullptr;
    for (auto& tap : g_taps) {
        if (!tap.active.load(std::memory_order_relaxed)) {
            target = &tap;
            break;
        }
    }
    if (target == nullptr) {
        g_capHits.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    const std::uint32_t channelId = static_cast<std::uint32_t>(
        reinterpret_cast<std::uintptr_t>(channel) & 0x7fffffffu) | 1u;

    // FMOD may retain this descriptor after createDSP returns.
    const auto* description = static_cast<const DspDescription*>(FmodChannelTap::description());
    void* dsp = nullptr;
    if (g_lockDsp != nullptr) g_lockDsp(fmodSystem);
    // Identity is filled in before addDSP: from that call on FMOD may run read() on
    // the mixer thread, and it must already know which channel it is describing.
    target->channel.store(channel, std::memory_order_release);
    target->channelId = channelId;
    target->dsp = nullptr;
    g_pendingTap = target;
    const Result created = g_createDsp(fmodSystem, description, &dsp);
    Result added = -1;
    if (created == 0 && dsp != nullptr) {
        target->dsp = dsp;
        added = g_addDsp(channel, -1, dsp);
    }
    g_pendingTap = nullptr;
    if (g_unlockDsp != nullptr) g_unlockDsp(fmodSystem);

    if (created != 0 || added != 0 || dsp == nullptr) {
        if (dsp != nullptr && g_releaseDsp != nullptr) g_releaseDsp(dsp);
        target->channel.store(nullptr, std::memory_order_release);
        target->dsp = nullptr;
        target->channelId = 0;
        g_attachFailures.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    target->active.store(true, std::memory_order_release);
    g_activeTaps.fetch_add(1, std::memory_order_relaxed);
    return channelId;
}

void FmodChannelTap::detach(std::uint32_t tapId) noexcept {
    if (tapId == 0) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& tap : g_taps) {
        if (tap.channelId != tapId) continue;
        retireTapLocked(tap, /*channelStillValid=*/true);
        return;
    }
}

void FmodChannelTap::detachChannel(void* channel) noexcept {
    if (channel == nullptr) return;
    // Lock-free fast exit for the 99.999% case where no active tap owns `channel`.
    bool maybeOwned = false;
    for (const auto& tap : g_taps) {
        if (tap.active.load(std::memory_order_relaxed) &&
            tap.channel.load(std::memory_order_relaxed) == channel) {
            maybeOwned = true;
            break;
        }
    }
    if (!maybeOwned) return;

    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& tap : g_taps) {
        if (tap.channel.load(std::memory_order_relaxed) != channel ||
            !tap.active.load(std::memory_order_relaxed)) {
            continue;
        }
        bool valid = true;
        if (g_isPlaying != nullptr) {
            bool playing = false;
            valid = (g_isPlaying(channel, &playing) == 0);
        }
        retireTapLocked(tap, valid);
    }
}

void FmodChannelTap::stop() noexcept {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (auto& tap : g_taps) {
            void* const ch = tap.channel.load(std::memory_order_relaxed);
            if (!tap.active.load(std::memory_order_relaxed) && tap.dsp == nullptr &&
                ch == nullptr) {
                continue;
            }
            bool valid = true;
            if (ch != nullptr && g_isPlaying != nullptr) {
                bool playing = false;
                valid = (g_isPlaying(ch, &playing) == 0);
            }
            retireTapLocked(tap, valid);
        }
        g_activeTaps.store(0, std::memory_order_relaxed);
    }
    g_lastActiveAudioNs.store(0, std::memory_order_relaxed);
}

void FmodChannelTap::forEachActiveChannel(
    void (*visitor)(void* channel) noexcept) noexcept {
    if (visitor == nullptr) return;
    std::array<void*, kMaxTaps> snapshot{};
    std::size_t count = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        reapFinishedTapsLocked();
        for (const auto& tap : g_taps) {
            void* const ch = tap.channel.load(std::memory_order_relaxed);
            if (tap.active.load(std::memory_order_relaxed) && ch != nullptr) {
                snapshot[count++] = ch;
            }
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        visitor(snapshot[i]);
    }
}

std::uint64_t FmodChannelTap::lastActiveAudioNs() noexcept {
    return g_lastActiveAudioNs.load(std::memory_order_relaxed);
}

#if defined(SPZR_HOST_TEST)
void FmodChannelTap::resetActiveAudioForTest() noexcept {
    g_lastActiveAudioNs.store(0, std::memory_order_relaxed);
}
#endif

FmodChannelTap::Status FmodChannelTap::status() noexcept {
    Status out;
    out.activeTaps = g_activeTaps.load(std::memory_order_relaxed);
    out.callbacks = g_callbacks.load(std::memory_order_relaxed);
    out.ringFull = g_ringFull.load(std::memory_order_relaxed);
    out.attachFailures = g_attachFailures.load(std::memory_order_relaxed);
    out.capHits = g_capHits.load(std::memory_order_relaxed);
    return out;
}

const void* FmodChannelTap::description() noexcept {
    static const DspDescription description = makeDescription();
    return &description;
}

} // namespace sprbedrock::audio
