#include "audio/FmodMasterEfxBridge.hpp"

#include "audio/FmodChannelTap.hpp"
#include "audio/FmodSourceTap.hpp"
#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

#include "audio/FmodDspAbi.hpp"
#include <AL/alext.h>
#include <AL/efx.h>
#include "audio/OpenAlSoftEfx.hpp"
#include "audio/PushSourceRenderer.hpp"
#if !defined(SPZR_NEWER_SUPPORT)
#include "audio/ReverbPitchFollower.hpp"
#include "audio/UnderwaterDrowningDsp.hpp"
#endif
#include "spr/EnvironmentProbe.hpp"
#include "spr/SoundPhysicsConfig.hpp"
#include "spzr/AcousticPermission.hpp"
#include "spzr/Log.hpp"
#include "spzr/SendSmoothing.hpp"

namespace sprbedrock::audio {
namespace {

using fmodabi::DspDescription;
using fmodabi::DspState;
using Result = fmodabi::Result;

constexpr std::uint32_t kPluginSdkVersion = 110;
constexpr int kChannels = 2;
constexpr int kMaxBlockFrames = 2048;
constexpr int kQueueSlots = 4;
constexpr auto kFreshnessWindow = std::chrono::milliseconds(2000);
// Transparent C1-continuous soft-knee limiter (linear with unity slope up to `knee`,
// smooth asymptote to `ceiling` < 1.0) so summing dry FMOD audio + EFX reverb/echo
// never hard-clips Android's AAudio/OpenSLES output stage on loud stacked impacts.
inline float softLimit(float x, float knee, float ceiling) noexcept {
    if (!std::isfinite(x)) return 0.0f;
    const float ax = std::abs(x);
    if (ax <= knee) return x;
    const float head = ceiling - knee;
    if (head <= 1.0e-5f) return std::copysign(ceiling, x);
    const float excess = ax - knee;
    const float y = knee + (head * excess) / (head + excess);
    return std::copysign(y, x);
}

struct Block {
    std::array<float, kMaxBlockFrames * kChannels> samples{};
    int frames{0};
    std::uint64_t sequence{0};
    bool uiSilentInput{false};
};

// Single-producer / single-consumer lock-free ring. Producer never blocks.
class BlockRing {
public:
    Block* producerSlot() noexcept {
        const std::size_t write = write_.load(std::memory_order_relaxed);
        const std::size_t read = read_.load(std::memory_order_acquire);
        if (write - read >= static_cast<std::size_t>(kQueueSlots - 1)) {
            overruns_.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        return &blocks_[write % kQueueSlots];
    }
    void publish() noexcept {
        write_.fetch_add(1, std::memory_order_release);
    }
    Block* consumerSlot() noexcept {
        const std::size_t r = read_.load(std::memory_order_relaxed);
        if (r == write_.load(std::memory_order_acquire)) return nullptr;
        return &blocks_[r % kQueueSlots];
    }
    void release() noexcept {
        read_.store(read_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }
    std::uint64_t overruns() const noexcept { return overruns_.load(std::memory_order_relaxed); }
    void reset() noexcept {
        write_.store(0, std::memory_order_relaxed);
        read_.store(0, std::memory_order_relaxed);
        overruns_.store(0, std::memory_order_relaxed);
    }

private:
    std::array<Block, kQueueSlots> blocks_{};
    std::atomic<std::size_t> write_{0};
    std::atomic<std::size_t> read_{0};
    std::atomic<std::uint64_t> overruns_{0};
};

using CreateDspFn = Result (*)(void* system, const DspDescription*, void** out);
using AddDspFn = Result (*)(void* channelControl, int index, void* dsp);
using RemoveDspFn = Result (*)(void* channelControl, void* dsp);
using ReleaseDspFn = Result (*)(void* dsp);
using GetSoftwareFormatFn = Result (*)(void* system, int* rate, int* speakerMode, int* raw);
using GetMasterGroupFn = Result (*)(void* system, void** group);
using LockDspFn = Result (*)(void* system);
using UnlockDspFn = Result (*)(void* system);

constexpr const char* kCreateDspSym = "_ZN4FMOD6System9createDSPEPK20FMOD_DSP_DESCRIPTIONPPNS_3DSPE";
constexpr const char* kAddDspSym = "_ZN4FMOD14ChannelControl6addDSPEiPNS_3DSPE";
constexpr const char* kRemoveDspSym = "_ZN4FMOD14ChannelControl9removeDSPEPNS_3DSPE";
constexpr const char* kReleaseDspSym = "_ZN4FMOD3DSP7releaseEv";
constexpr const char* kFormatSym = "_ZN4FMOD6System17getSoftwareFormatEPiP16FMOD_SPEAKERMODES1_";
constexpr const char* kMasterSym = "_ZN4FMOD6System21getMasterChannelGroupEPPNS_12ChannelGroupE";
constexpr const char* kLockSym = "_ZN4FMOD6System7lockDSPEv";
constexpr const char* kUnlockSym = "_ZN4FMOD6System9unlockDSPEv";

std::mutex g_mutex;
BlockRing g_inRing;   // mixer -> worker (dry input copy)
BlockRing g_outRing;  // worker -> mixer (pure permission-gated wet return)
std::atomic<bool> g_reverb{true};
std::atomic<bool> g_echo{true};
std::atomic<float> g_wet{0.0f};

std::mutex g_acousticsMutex;
spr::AcousticResult g_acoustics{};
bool g_haveAcoustics = false;
std::chrono::steady_clock::time_point g_acousticsTime{};
std::atomic<std::uint64_t> g_acousticUpdates{0};
std::atomic<std::uint64_t> g_failClosedBlocks{0};

std::atomic<float> g_roomDecay{0.0f};
std::atomic<float> g_roomDensity{0.0f};
std::atomic<float> g_roomGainHF{1.0f};
std::atomic<bool> g_roomShapePending{false};
std::atomic<std::uint64_t> g_roomShapes{0};
std::atomic<float> g_appliedRoomDecay{0.0f};
std::atomic<float> g_appliedRoomDensity{0.0f};

std::atomic<bool> g_inputPermitted{false};
std::atomic<bool> g_tailActive{false};
std::atomic<float> g_outputPermission{0.0f};

std::atomic<std::uint64_t> g_uiGateWindowNs{500'000'000ULL};  // 500 ms
std::atomic<bool> g_uiGateActive{false};
std::atomic<std::uint64_t> g_uiGateBlocks{0};
std::atomic<std::uint64_t> g_uiCallbackBypassBlocks{0};
std::atomic<std::uint64_t> g_uiGateEvaluations{0};
std::atomic<std::uint64_t> g_uiGateLastDeltaNs{0};
std::atomic<float> g_lastReverbSend{0.0f};
std::atomic<float> g_lastEchoSend{0.0f};
std::atomic<int> g_wiredSends{0};
std::atomic<bool> g_wiredEcho{false};
std::atomic<bool> g_wiredReverb{false};
std::thread g_worker;
std::atomic<bool> g_workerRun{false};
std::atomic<bool> g_workerReady{false};
std::atomic<bool> g_dryOnly{true};
std::atomic<std::uint64_t> g_processed{0};
std::atomic<std::uint64_t> g_callbackSequence{0};
std::atomic<std::uint64_t> g_dryBlocks{0};
std::atomic<int> g_sampleRate{0};
std::atomic<int> g_auxSends{0};
#if !defined(SPZR_NEWER_SUPPORT)
std::atomic<float> g_appliedPitchRatio{1.0f};
std::atomic<bool> g_underwaterTarget{false};
std::atomic<bool> g_underwaterFastClear{false};
std::atomic<std::uint64_t> g_underwaterHeartbeatNs{0};
std::atomic<float> g_underwaterSubmersion{0.0f};
std::atomic<bool> g_underwaterResetReq{false};
// Owned exclusively by FMOD's serialized master DSP readCallback (zero locks/allocs).
UnderwaterDrowningDsp g_underwaterDsp{};
#endif

void* g_system = nullptr;
void* g_group = nullptr;
void* g_dsp = nullptr;
CreateDspFn g_createDsp = nullptr;
AddDspFn g_addDsp = nullptr;
RemoveDspFn g_removeDsp = nullptr;
ReleaseDspFn g_releaseDsp = nullptr;
LockDspFn g_lockDsp = nullptr;
UnlockDspFn g_unlockDsp = nullptr;

bool validateAcoustics(const spr::AcousticResult& a, float& maxReverbSend) noexcept {
    maxReverbSend = 0.0f;
    if (!a.evaluated) return false;
    if (!std::isfinite(a.echoSendGain)) return false;
    for (std::size_t i = 0; i < a.sendGain.size(); ++i) {
        if (!std::isfinite(a.sendGain[i]) || !std::isfinite(a.sendCutoff[i])) return false;
        if (a.sendGain[i] < 0.0f) return false;
        maxReverbSend = std::max(maxReverbSend, std::clamp(a.sendGain[i], 0.0f, 1.0f));
    }
    if (a.echoSendGain < 0.0f) return false;
    if (a.echoSendGain > 1.0e-5f) {
        if (!std::isfinite(a.echoDelay) || !std::isfinite(a.echoLrDelay) ||
            !std::isfinite(a.echoDamping) || !std::isfinite(a.echoFeedback) ||
            !std::isfinite(a.echoSpread)) {
            return false;
        }
    }
    return true;
}

// True when master-bus INPUT into OpenAL EFX must be muted so menu/UI audio stays
// 100% dry while any already-ringing world reverb/echo tail in OpenAL decays naturally.
bool isMenuInputGated(std::uint64_t nowNs, std::uint64_t& outDeltaNs) noexcept {
    const std::uint64_t window = g_uiGateWindowNs.load(std::memory_order_relaxed);
    const std::uint64_t lastUi = FmodSourceTap::lastUiSoundNs();
    const std::uint64_t delta = (lastUi != 0 && nowNs >= lastUi) ? (nowNs - lastUi) : 0;
    outDeltaNs = delta;
    if (window == 0 || lastUi == 0 || nowNs < lastUi) return false;
    const std::uint64_t lastWorld = FmodSourceTap::lastWorld3DSoundNs();
    if (lastWorld > 0) {
        if (lastWorld >= lastUi) {
            // A 3D world sound started after the last UI click (gameplay resumed or
            // active world next to inventory): keep input closed just long enough for
            // the dry UI click transient to finish, then reopen smoothly.
            constexpr std::uint64_t kPostResumeClickNs = 220'000'000ULL;
            return delta <= std::min(window, kPostResumeClickNs);
        }
        // Already-playing continuous 3D world stream (such as a Jukebox music disc,
        // waterfall, or portal whose single playSound fired before the UI click):
        // keep input strictly muted for the FULL post-UI guard (>= 750 ms) so every
        // menu/UI click, slider, and screen transition finishes 100% dry, and only
        // reopen once an unpaused explicit-3D channel tap proves sustained audible
        // world audio after that guard. Main menu, silent/2D-only pause or settings
        // screens, 2D menu/game music, and paused singleplayer channels never update
        // lastActiveAudioNs(), so all menus remain 100% gated for the full session.
        constexpr std::uint64_t kMinPostUiStreamGuardNs = 750'000'000ULL;
        const std::uint64_t streamGuardNs = std::max(window, kMinPostUiStreamGuardNs);
        const std::uint64_t lastStream3D = FmodChannelTap::lastActiveAudioNs();
        if (delta > streamGuardNs && lastStream3D > lastUi &&
            (lastStream3D - lastUi) > streamGuardNs) {
            return false;
        }
        // Inside pause/settings/menu screen (zero 3D world audio since UI interaction):
        // hold EFX input closed across the menu session while prior cave reverb decays.
        constexpr std::uint64_t kMenuSessionHoldNs = 60'000'000'000ULL;
        return delta <= std::max(window, kMenuSessionHoldNs);
    }
    return delta <= window;
}

void workerLoop() noexcept {
    OpenAlSoftEfx efx;
    const int rate = g_sampleRate.load(std::memory_order_acquire);
    if (!efx.initializeLoopback(rate)) {
        SPZR_LOGW("EFX bridge: loopback init failed at {} Hz; master DSP stays dry",
                  static_cast<int>(rate));
        g_workerReady.store(false, std::memory_order_release);
        g_dryOnly.store(true, std::memory_order_release);
        g_workerRun.store(false, std::memory_order_release);
        return;
    }
    g_auxSends.store(efx.maxAuxiliarySends(), std::memory_order_release);

    ALCcontext* previous = efx.makeCurrent();
    if (alcGetCurrentContext() != efx.context()) {
        SPZR_LOGW("EFX bridge: the loopback context is not current on the worker thread; "
                  "staying dry");
        efx.restoreCurrent(previous);
        efx.shutdown();
        g_workerReady.store(false, std::memory_order_release);
        g_dryOnly.store(true, std::memory_order_release);
        g_workerRun.store(false, std::memory_order_release);
        return;
    }

    spr::SoundPhysicsConfig config;
    const bool bandsOk = efx.configureLoopbackVoicing(config);
    const bool perSource = PushSourceRenderer::start(efx.outputRate());
    SPZR_LOGI("per-source renderer: {} (cap={} sources)", perSource ? "enabled" : "disabled",
              static_cast<int>(PushSourceRenderer::kMaxSources));
    if (!bandsOk)
        SPZR_LOGW("EFX bridge: reverb bands rejected; staying on configured slot state");

    ALuint source = 0;
    ALuint muteDirect = 0;
    alGenSources(1, &source);
    alGenFilters(1, &muteDirect);
    if (source == 0 || muteDirect == 0) {
        SPZR_LOGW("EFX bridge: loopback source/filter allocation failed; staying dry");
        if (muteDirect != 0) alDeleteFilters(1, &muteDirect);
        if (source != 0) alDeleteSources(1, &source);
        if (PushSourceRenderer::running()) PushSourceRenderer::stop();
        efx.restoreCurrent(previous);
        efx.shutdown();
        g_workerReady.store(false, std::memory_order_release);
        g_dryOnly.store(true, std::memory_order_release);
        g_workerRun.store(false, std::memory_order_release);
        return;
    }

    // Pure wet return architecture: FMOD's callback copies live dry audio at zero
    // latency without duplication or comb filtering. OpenAL's direct path is muted
    // (AL_DIRECT_FILTER gain 0 leaves auxiliary sends at full measured strength),
    // so alcRenderSamplesSOFT renders exclusively the EFX reverb + echo return.
    alSourcei(source, AL_LOOPING, AL_FALSE);
    alSourcei(source, AL_SOURCE_RELATIVE, AL_TRUE);
    alSource3f(source, AL_POSITION, 0.0f, 0.0f, 0.0f);
    alFilteri(muteDirect, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
    alFilterf(muteDirect, AL_LOWPASS_GAIN, 0.0f);
    alFilterf(muteDirect, AL_LOWPASS_GAINHF, 0.0f);
    alSourcei(source, AL_DIRECT_FILTER, static_cast<ALint>(muteDirect));
    while (alGetError() != AL_NO_ERROR) {}

    auto renderSamples = reinterpret_cast<void (*)(ALCdevice*, ALCvoid*, ALCsizei)>(
        alcGetProcAddress(efx.device(), "alcRenderSamplesSOFT"));
    if (renderSamples == nullptr) {
        SPZR_LOGW("EFX bridge: alcRenderSamplesSOFT unavailable; staying dry");
        alSourceStop(source);
        alSourcei(source, AL_DIRECT_FILTER, AL_FILTER_NULL);
        alDeleteFilters(1, &muteDirect);
        alDeleteSources(1, &source);
        if (PushSourceRenderer::running()) PushSourceRenderer::stop();
        efx.restoreCurrent(previous);
        efx.shutdown();
        g_workerReady.store(false, std::memory_order_release);
        g_dryOnly.store(true, std::memory_order_release);
        g_workerRun.store(false, std::memory_order_release);
        return;
    }

    // All sends start strictly at zero gain. Engine is initialized and ready, never
    // audible until valid fresh world acoustics authorize input and output.
    const bool wired = efx.wireLoopbackSource(source, 0.0f, 0.0f);
    efx.applySilentSends(source);
    alSourcei(source, AL_DIRECT_FILTER, static_cast<ALint>(muteDirect));
    const auto wiring = efx.inspectWiring(source);
    g_wiredSends.store(wiring.auxiliarySends, std::memory_order_relaxed);
    g_wiredEcho.store(wiring.echoSendIndex >= 0, std::memory_order_relaxed);
    g_wiredReverb.store(wiring.reverbSendIndex >= 0, std::memory_order_relaxed);

    g_workerReady.store(true, std::memory_order_release);
    g_dryOnly.store(false, std::memory_order_release);
    SPZR_LOGI("OpenAL Soft EFX master DSP ready (rate={} Hz, auxSends={}, loopback={}, defaultSilent=true)",
              efx.outputRate(), efx.maxAuxiliarySends(), efx.isLoopback());
    SPZR_LOGI("EFX send wiring: wired={} reverbSend={} echoSend={} error=0x{:x}", wired,
              wiring.reverbSendIndex, wiring.echoSendIndex,
              static_cast<unsigned>(wiring.lastError));
    if (!wired || wiring.reverbSendIndex < 0)
        SPZR_LOGW("EFX bridge: loopback source is not connected to the reverb slot");

    const bool useFloat32 = (alIsExtensionPresent("AL_EXT_float32") == AL_TRUE);
    std::vector<ALuint> queued;
    queued.reserve(8);
    std::vector<float> rendered(static_cast<std::size_t>(kMaxBlockFrames) * kChannels, 0.0f);
    std::vector<float> floatInput(static_cast<std::size_t>(kMaxBlockFrames) * kChannels, 0.0f);
    std::vector<short> pcm(static_cast<std::size_t>(kMaxBlockFrames) * kChannels, 0);
    std::array<float, 4> smoothedReverbSend{};
    float smoothedEchoSend = 0.0f;
    float prevMixGain = 0.0f;
    float dryRmsEnv = 0.0f;
    float wetRmsEnv = 0.0f;
    float autoLevelGain = 1.0f;
    float menuHoldSeconds = 0.0f;
    float menuTailGain = 1.0f;
    spzr::audio::AcousticPermission permission;
    bool pendingShapeDeferred = false;
    float deferredDecay = 0.0f;
    float deferredDensity = 0.0f;
    float deferredGainHF = 1.0f;
#if !defined(SPZR_NEWER_SUPPORT)
    ReverbPitchFollower pitchFollower{};
    pitchFollower.configure(efx.outputRate());
#endif

    while (g_workerRun.load(std::memory_order_acquire)) {
        Block* in = g_inRing.consumerSlot();
        if (in == nullptr) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        const int frames = std::min(in->frames, kMaxBlockFrames);
        if (frames <= 0) {
            g_inRing.release();
            continue;
        }

        // Evaluate UI/menu input gate BEFORE stepping AcousticPermission or routing
        // sends: menu/UI audio never enters Reverb or Echo, while any already-ringing
        // world reverb tail from before opening the menu decays out naturally instead
        // of being hard-cut mid-tail.
        const std::uint64_t nowNs = FmodSourceTap::nowMonotonicNs();
        std::uint64_t uiDeltaNs = 0;
        const bool uiRecent = isMenuInputGated(nowNs, uiDeltaNs);
        const bool uiGated = uiRecent || in->uiSilentInput;
        g_uiGateLastDeltaNs.store(uiDeltaNs, std::memory_order_relaxed);
        g_uiGateEvaluations.fetch_add(1, std::memory_order_relaxed);
        g_uiGateActive.store(uiGated, std::memory_order_relaxed);
        if (uiGated) {
            g_uiGateBlocks.fetch_add(1, std::memory_order_relaxed);
        }

        const auto now = std::chrono::steady_clock::now();
        spr::AcousticResult acoustics{};
        bool fresh = false;
        {
            std::lock_guard<std::mutex> lock(g_acousticsMutex);
            acoustics = g_acoustics;
            fresh = g_haveAcoustics &&
                    now >= g_acousticsTime &&
                    (now - g_acousticsTime) < kFreshnessWindow;
        }

        float reverbEnergy = 0.0f;
        const bool valid = fresh && validateAcoustics(acoustics, reverbEnergy);
        const bool reverbOn = g_reverb.load(std::memory_order_relaxed);
        const bool echoOn = g_echo.load(std::memory_order_relaxed);
        const float rawWet = g_wet.load(std::memory_order_relaxed);
        const float baseWet = std::isfinite(rawWet) ? std::clamp(rawWet, 0.0f, 0.85f) : 0.0f;
        // Balanced wet scaling: audible, natural spatial bloom across houses and caves
        // without pushing overall game audio volume up inside large resonant caverns.
        const float reverbMix =
            baseWet > 1.0e-5f ? std::clamp(0.38f + 0.50f * baseWet, 0.0f, 0.88f) : 0.0f;

        const bool reverbAllowed =
            !uiGated && valid && reverbOn && baseWet > 1.0e-5f && reverbEnergy > 1.0e-5f
#if !defined(SPZR_NEWER_SUPPORT)
            && g_underwaterSubmersion.load(std::memory_order_relaxed) < 0.85f
#endif
            ;
        const bool echoAllowed =
            !uiGated && valid && echoOn && acoustics.echoSendGain > 1.0e-5f
#if !defined(SPZR_NEWER_SUPPORT)
            && g_underwaterSubmersion.load(std::memory_order_relaxed) < 0.35f
#endif
            ;
        const bool allowed = reverbAllowed || echoAllowed;

        const float dt = rate > 0 ? static_cast<float>(frames) / static_cast<float>(rate) : 0.01f;
        const double nowSeconds = std::chrono::duration<double>(now.time_since_epoch()).count();
        // While live world acoustics are fresh and valid (e.g. stepping out of a huge
        // cave mouth into open air), let the previously accumulated room tail decay for
        // up to its full measured T60 (up to 30.0 s) while blocking all new outdoor
        // input. When measurements expire or the world unloads (!valid), enforce the
        // strict 3.0 s bounded fail-close tail + 200 ms fade to exact zero.
        const double tailHoldSeconds = (valid && !uiGated)
            ? std::clamp(static_cast<double>(efx.roomDecay()) * 1.15,
                         spzr::audio::AcousticPermission::kTailSeconds,
                         spzr::audio::AcousticPermission::kMaxTailSeconds)
            : spzr::audio::AcousticPermission::kTailSeconds;
        const float outputPerm = (reverbOn || echoOn)
            ? permission.step(allowed, nowSeconds, dt, tailHoldSeconds)
            : (permission.reset(), 0.0f);

        g_inputPermitted.store(permission.inputAllowed, std::memory_order_relaxed);
        g_tailActive.store(permission.tailActive, std::memory_order_relaxed);
        g_outputPermission.store(outputPerm, std::memory_order_relaxed);

        // Unqueue finished streaming buffers every block to keep memory bounded.
        ALint doneCount = 0;
        alGetSourcei(source, AL_BUFFERS_PROCESSED, &doneCount);
        while (doneCount-- > 0 && !queued.empty()) {
            ALuint finished = 0;
            alSourceUnqueueBuffers(source, 1, &finished);
            if (finished != 0) alDeleteBuffers(1, &finished);
            queued.erase(queued.begin());
        }

        // Capture any newly published room shape; commit to OpenAL slots only while
        // reverb input is actively permitted so decaying tails (including when opening
        // the pause menu or walking outdoors) are never reshaped or truncated.
        if (g_roomShapePending.exchange(false, std::memory_order_acq_rel)) {
            deferredDecay = g_roomDecay.load(std::memory_order_relaxed);
            deferredDensity = g_roomDensity.load(std::memory_order_relaxed);
            deferredGainHF = g_roomGainHF.load(std::memory_order_relaxed);
            pendingShapeDeferred = std::isfinite(deferredDecay) && deferredDecay > 0.0f;
            if (!pendingShapeDeferred) {
                g_appliedRoomDecay.store(0.0f, std::memory_order_relaxed);
                g_appliedRoomDensity.store(0.0f, std::memory_order_relaxed);
            }
        }
        if (pendingShapeDeferred && reverbAllowed) {
            if (efx.applyReverbShape(deferredDecay, deferredDensity, deferredGainHF)) {
                g_appliedRoomDecay.store(efx.roomDecay(), std::memory_order_relaxed);
                g_appliedRoomDensity.store(efx.roomDensity(), std::memory_order_relaxed);
            }
            pendingShapeDeferred = false;
        }

        if (allowed) {
            // Queue the incoming block into the wet-only loopback source only when
            // input permission is granted; during silent/tail states no new game
            // audio enters the OpenAL source queue at all. Stream float32 directly
            // with gentle input headroom so stacked loud transient sounds never clip
            // on entry to the EAX reverb FDN or Echo delay line.
            const std::size_t sampleCount = static_cast<std::size_t>(frames) * kChannels;
            for (std::size_t i = 0; i < sampleCount; ++i) {
                floatInput[i] = softLimit(in->samples[i], 0.80f, 0.97f);
            }
#if !defined(SPZR_NEWER_SUPPORT)
            // OG 1.26.52: track downward dry pitch movement (e.g. C4 -> C3) and apply
            // reciprocal pre-shift so new lower notes align with the shifted wet tail.
            pitchFollower.prepareWetInput(floatInput.data(), frames, true);
#endif
            ALuint queueBuffer = 0;
            alGenBuffers(1, &queueBuffer);
            if (queueBuffer != 0) {
                if (useFloat32) {
                    alBufferData(queueBuffer, AL_FORMAT_STEREO_FLOAT32, floatInput.data(),
                                 static_cast<ALsizei>(sampleCount * sizeof(float)),
                                 efx.outputRate());
                } else {
                    for (std::size_t i = 0; i < sampleCount; ++i) {
                        const float v = softLimit(floatInput[i], 0.80f, 0.97f);
                        pcm[i] = static_cast<short>(v * 32767.0f);
                    }
                    alBufferData(queueBuffer, AL_FORMAT_STEREO16, pcm.data(),
                                 static_cast<ALsizei>(sampleCount * sizeof(short)),
                                 efx.outputRate());
                }
                alSourceQueueBuffers(source, 1, &queueBuffer);
                if (const ALenum queueError = alGetError(); queueError != AL_NO_ERROR) {
                    static bool warnedQueue = false;
                    if (!warnedQueue) {
                        warnedQueue = true;
                        SPZR_LOGW("EFX bridge: loopback buffer queue failed (0x{:x})",
                                  static_cast<unsigned>(queueError));
                    }
                    alDeleteBuffers(1, &queueBuffer);
                } else {
                    queued.push_back(queueBuffer);
                }
            }
            ALint state = 0;
            alGetSourcei(source, AL_SOURCE_STATE, &state);
            if (state != AL_PLAYING) alSourcePlay(source);

            for (std::size_t i = 0; i < acoustics.sendGain.size(); ++i) {
                if (!reverbOn) {
                    smoothedReverbSend[i] = 0.0f;
                } else {
                    const float target = reverbAllowed
                        ? std::clamp(acoustics.sendGain[i] * reverbMix, 0.0f, 1.0f)
                        : 0.0f;
                    smoothedReverbSend[i] =
                        spzr::audio::smoothSend(smoothedReverbSend[i], target, dt);
                }
                acoustics.sendGain[i] = smoothedReverbSend[i];
            }
            if (!echoOn) {
                smoothedEchoSend = 0.0f;
            } else {
                const float echoTarget = echoAllowed
                    ? std::clamp(acoustics.echoSendGain, 0.0f, 1.0f)
                    : 0.0f;
                smoothedEchoSend = spzr::audio::smoothSend(smoothedEchoSend, echoTarget, dt);
            }
            acoustics.echoSendGain = smoothedEchoSend;
            // Direct dry path on the loopback source always stays at zero; per-source
            // occlusion operates on individual FMOD channels via FmodSourceOcclusion.
            acoustics.directGain = 0.0f;
            acoustics.directCutoff = 0.0f;
            efx.applyLoopbackAcoustics(source, acoustics, 1.0f);
            alSourcei(source, AL_DIRECT_FILTER, static_cast<ALint>(muteDirect));

            const float maxSend =
                *std::max_element(acoustics.sendGain.begin(), acoustics.sendGain.end());
            g_lastReverbSend.store(maxSend, std::memory_order_relaxed);
            g_lastEchoSend.store(smoothedEchoSend, std::memory_order_relaxed);
        } else {
#if !defined(SPZR_NEWER_SUPPORT)
            // Hold the ending OG pitch ratio across the entire continuing tail decay.
            pitchFollower.prepareWetInput(nullptr, frames, false);
#endif
            // Permission withheld: mute all incoming sends immediately while leaving
            // EFX effect slots untouched so already-generated tails decay naturally
            // through the bounded 3 s window and 200 ms fade to zero.
            efx.applySilentSends(source);
            alSourcei(source, AL_DIRECT_FILTER, static_cast<ALint>(muteDirect));
            smoothedReverbSend.fill(0.0f);
            smoothedEchoSend = 0.0f;
            g_lastReverbSend.store(0.0f, std::memory_order_relaxed);
            g_lastEchoSend.store(0.0f, std::memory_order_relaxed);
            if (!uiGated) {
                g_failClosedBlocks.fetch_add(1, std::memory_order_relaxed);
            }
        }

        // Pump per-source channels BEFORE rendering so permitted channel sends feed
        // this block's EFX render and gated channels are drained silently.
        if (PushSourceRenderer::running()) {
#if !defined(SPZR_NEWER_SUPPORT)
            PushSourceRenderer::pumpGated(rendered.data(), frames, allowed,
                                          reverbAllowed, echoAllowed,
                                          reverbAllowed ? baseWet : 0.0f,
                                          pitchFollower.preShiftRatio());
#else
            PushSourceRenderer::pumpGated(rendered.data(), frames, allowed,
                                          reverbAllowed, echoAllowed,
                                          reverbAllowed ? baseWet : 0.0f);
#endif
        }

        // Advance the loopback mixer every block so accumulated tails drain cleanly,
        // buffer queues flush, and re-entry never replays stale effect memory.
        const std::size_t count = static_cast<std::size_t>(frames) * kChannels;
        std::fill_n(rendered.begin(), count, 0.0f);
        renderSamples(efx.device(), rendered.data(), frames);

#if !defined(SPZR_NEWER_SUPPORT)
        {
            double rawWetSq = 0.0;
            for (std::size_t i = 0; i < count; ++i) {
                const float w = std::isfinite(rendered[i]) ? rendered[i] : 0.0f;
                rawWetSq += static_cast<double>(w) * w;
            }
            const float rawWetRms = count > 0
                ? static_cast<float>(std::sqrt(rawWetSq / static_cast<double>(count)))
                : 0.0f;
            pitchFollower.processWetOutput(rendered.data(), frames, rawWetRms);
            g_appliedPitchRatio.store(pitchFollower.appliedRatio(), std::memory_order_relaxed);
        }
#endif

        // Smooth distortion-free RMS level guard for sustained loud audio in large
        // caves: transparent (gain = 1.0) on normal footsteps and decaying tails, while
        // preventing multi-second FDN accumulation from boosting overall game volume
        // when dense action/waterfalls/mining feed all 4 reverb bands continuously.
        double drySq = 0.0;
        double wetSq = 0.0;
        if (allowed) {
            for (std::size_t i = 0; i < count; ++i) {
                const float d = std::isfinite(in->samples[i]) ? in->samples[i] : 0.0f;
                drySq += static_cast<double>(d) * d;
            }
        }
        for (std::size_t i = 0; i < count; ++i) {
            const float w = std::isfinite(rendered[i]) ? rendered[i] : 0.0f;
            wetSq += static_cast<double>(w) * w;
        }
        const float blockDryRms =
            count > 0 ? static_cast<float>(std::sqrt(drySq / static_cast<double>(count))) : 0.0f;
        const float blockWetRms =
            count > 0 ? static_cast<float>(std::sqrt(wetSq / static_cast<double>(count))) : 0.0f;
        const float dryTau = blockDryRms > dryRmsEnv ? 0.045f : 0.42f;
        const float wetTau = blockWetRms > wetRmsEnv ? 0.025f : 0.20f;
        dryRmsEnv += (blockDryRms - dryRmsEnv) * std::clamp(1.0f - std::exp(-dt / dryTau), 0.0f, 1.0f);
        wetRmsEnv += (blockWetRms - wetRmsEnv) * std::clamp(1.0f - std::exp(-dt / wetTau), 0.0f, 1.0f);
        // Monotonic steady-state loud-mix guard with elevated free-tail headroom:
        //   * Free-decaying reverb tails and discrete echo repeats up to 0.060 RMS
        //     (-24.4 dBFS) pass at exact unity gain (1.0) with zero compression, zero
        //     upward swell on note-off, and zero pumping all the way across 30 s decays.
        //   * During dense continuous loud game audio, sustained wet RMS is held at
        //     <= ~0.48 * dry RMS (~ -6.4 dB below dry -> total dry+wet loudness rise
        //     <= ~+1.2..+1.5 dB even in huge 30 s caverns, strictly clip-free).
        //   * While pause/menu fade is active (uiGated), autoLevelGain never ramps up so
        //     the pre-menu reverb tail decays strictly monotonically to zero.
        const float maxWetRms = std::clamp(0.46f * dryRmsEnv, 0.060f, 0.165f);
        float targetAutoGain = (wetRmsEnv > maxWetRms && wetRmsEnv > 1.0e-5f)
            ? std::clamp(maxWetRms / wetRmsEnv, 0.10f, 1.0f)
            : 1.0f;
        if (uiGated) {
            targetAutoGain = std::min(targetAutoGain, autoLevelGain);
        }
        const float gainTau = targetAutoGain < autoLevelGain ? 0.020f : 0.26f;
        autoLevelGain += (targetAutoGain - autoLevelGain) *
                         std::clamp(1.0f - std::exp(-dt / gainTau), 0.0f, 1.0f);

        // Smooth natural tail fade when opening the game/pause menu: let pre-menu room
        // reverb ring completely unattenuated for the first 0.25 s (so quick inventory
        // clicks never dip cave ambience and menu open never cuts abruptly), then glide
        // smoothly via a raised-cosine curve to exact 0.0 by 1.65 s so even ultra-long
        // cathedral caves melt away naturally behind the pause screen. Menu sounds
        // themselves are zero-gated at input from sample 0 and never enter EFX.
        if (uiGated) {
            menuHoldSeconds = std::min(menuHoldSeconds + dt, 10.0f);
            constexpr float kMenuNaturalHold = 0.25f;
            constexpr float kMenuCosineFade = 1.40f;
            if (menuHoldSeconds <= kMenuNaturalHold) {
                menuTailGain = 1.0f;
            } else if (menuHoldSeconds >= kMenuNaturalHold + kMenuCosineFade) {
                menuTailGain = 0.0f;
            } else {
                const float u = (menuHoldSeconds - kMenuNaturalHold) / kMenuCosineFade;
                menuTailGain = 0.5f * (1.0f + std::cos(3.14159265f * u));
            }
        } else {
            menuHoldSeconds = 0.0f;
            const float recover = std::clamp(dt / 0.055f, 0.0f, 1.0f);
            menuTailGain = std::min(1.0f, menuTailGain + recover);
        }

        const float curMixGain =
            std::clamp(outputPerm * autoLevelGain * menuTailGain, 0.0f, 1.0f);

        Block* out = g_outRing.producerSlot();
        if (out != nullptr) {
            out->frames = frames;
            out->sequence = in->sequence;
            out->uiSilentInput = false;
            if (curMixGain <= 0.0f && prevMixGain <= 0.0f) {
                std::fill_n(out->samples.begin(), count, 0.0f);
            } else {
                // Sample-accurate linear gain ramp across the block prevents any step or
                // zipper noise during menu-open fades, room exits, or level guarding.
                const float invFrames = frames > 1 ? 1.0f / static_cast<float>(frames) : 1.0f;
                const float deltaGain = (curMixGain - prevMixGain) * invFrames;
                float g = prevMixGain;
                for (int f = 0; f < frames; ++f) {
                    g += deltaGain;
                    const float gain = std::clamp(g, 0.0f, 1.0f);
                    const std::size_t base = static_cast<std::size_t>(f) * kChannels;
                    for (int ch = 0; ch < kChannels; ++ch) {
                        const float sample = rendered[base + static_cast<std::size_t>(ch)];
                        out->samples[base + static_cast<std::size_t>(ch)] =
                            std::isfinite(sample) ? softLimit(sample * gain, 0.24f, 0.36f) : 0.0f;
                    }
                }
            }
            g_outRing.publish();
        }
        prevMixGain = curMixGain;

        g_inRing.release();
        g_processed.fetch_add(1, std::memory_order_relaxed);
    }

    if (PushSourceRenderer::running()) PushSourceRenderer::stop();
    alSourceStop(source);
    alSourcei(source, AL_DIRECT_FILTER, AL_FILTER_NULL);
    ALint remaining = 0;
    alGetSourcei(source, AL_BUFFERS_QUEUED, &remaining);
    while (remaining-- > 0) {
        ALuint buf = 0;
        alSourceUnqueueBuffers(source, 1, &buf);
        if (buf != 0) alDeleteBuffers(1, &buf);
    }
    queued.clear();
    alDeleteFilters(1, &muteDirect);
    alDeleteSources(1, &source);
    efx.restoreCurrent(previous);
    efx.shutdown();
    g_inputPermitted.store(false, std::memory_order_relaxed);
    g_tailActive.store(false, std::memory_order_relaxed);
    g_outputPermission.store(0.0f, std::memory_order_relaxed);
    g_workerReady.store(false, std::memory_order_release);
}

// FMOD mixer thread. Zero locks, zero allocation, zero ALC/AL calls.
// Dry FMOD audio passes through bit-exact at zero latency; permission-gated wet EFX
// return is summed additively when available.
Result readCallback(DspState* state, float* in, float* out, unsigned int frames,
                    int channels, int* outChannels) noexcept {
    if (out == nullptr || in == nullptr || channels <= 0) return 1;
    if (outChannels != nullptr) *outChannels = channels;
    const std::size_t nframes = static_cast<std::size_t>(frames);
    const std::size_t nchannels = static_cast<std::size_t>(channels);
    if (nframes > std::numeric_limits<std::size_t>::max() / nchannels ||
        nframes * nchannels > std::numeric_limits<std::size_t>::max() / sizeof(float))
        return 1;
    const std::size_t samples = nframes * nchannels;
    if (out != in) std::memmove(out, in, samples * sizeof(float));

    const std::uint64_t nowNs = FmodSourceTap::nowMonotonicNs();
    std::uint64_t unusedDeltaNs = 0;
    const bool uiSilentInput = isMenuInputGated(nowNs, unusedDeltaNs);

#if !defined(SPZR_NEWER_SUPPORT)
    // OG 1.26.52 "Water Drowning Effect": applies smooth low-pass muffling and reduced
    // loudness to world audio regardless of channel layout or Reverb/Echo toggle state,
    // while strictly bypassing all menu/UI audio and self-clearing if the game-thread
    // heartbeat expires (> 450 ms).
    float underwaterWetScale = 1.0f;
    if (frames > 0) {
        if (g_underwaterResetReq.exchange(false, std::memory_order_acq_rel)) {
            g_underwaterDsp.reset();
            g_underwaterSubmersion.store(0.0f, std::memory_order_relaxed);
        } else {
            const bool rawSub = g_underwaterTarget.load(std::memory_order_relaxed);
            const std::uint64_t hb = g_underwaterHeartbeatNs.load(std::memory_order_relaxed);
            const bool authSub = UnderwaterDrowningDsp::isSubmersionAuthorized(
                rawSub, uiSilentInput, hb, nowNs);
            const bool fastClear =
                uiSilentInput || g_underwaterFastClear.load(std::memory_order_relaxed);
            const int sr = g_sampleRate.load(std::memory_order_relaxed);
            const float depth =
                g_underwaterDsp.processDry(out, frames, channels, sr, authSub, fastClear);
            if (!authSub && depth <= 1.0e-5f) {
                g_underwaterFastClear.store(false, std::memory_order_relaxed);
            }
            g_underwaterSubmersion.store(depth, std::memory_order_relaxed);
            underwaterWetScale = UnderwaterDrowningDsp::wetDensityScale(depth);
        }
    }
#endif

    if (channels != kChannels || frames == 0 || frames > kMaxBlockFrames ||
        g_dryOnly.load(std::memory_order_acquire)) return 0;

    // UI/menu input gate: NEVER feed menu audio into OpenAL EFX (send zeroed input
    // instead so menu clicks/sliders/music stay 100% dry), while continuing to advance
    // and sum the already-ringing OpenAL wet return so any pre-menu world reverb fades
    // out naturally instead of cutting off abruptly.
    if (uiSilentInput) {
        g_uiCallbackBypassBlocks.fetch_add(1, std::memory_order_relaxed);
    }

    const int frameCount = static_cast<int>(frames);
    const std::size_t sampleCount = static_cast<std::size_t>(frameCount) * kChannels;
    const std::uint64_t callbackSequence =
        g_callbackSequence.fetch_add(1, std::memory_order_relaxed) + 1;
    Block* slot = g_inRing.producerSlot();
    if (slot == nullptr) {
        g_dryBlocks.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    slot->frames = frameCount;
    slot->sequence = callbackSequence;
    slot->uiSilentInput = uiSilentInput;
    if (uiSilentInput) {
        std::fill_n(slot->samples.begin(), sampleCount, 0.0f);
    } else {
#if !defined(SPZR_NEWER_SUPPORT)
        if (underwaterWetScale <= 1.0e-4f) {
            // Fully submerged: zero wet input (dense water eliminates room reverb/echo).
            std::fill_n(slot->samples.begin(), sampleCount, 0.0f);
        } else if (underwaterWetScale < 0.999f) {
            for (std::size_t i = 0; i < sampleCount; ++i) {
                const float s = out[i];
                slot->samples[i] = std::isfinite(s) ? (s * underwaterWetScale) : 0.0f;
            }
        } else {
            // Important: copy raw `in` when on dry land so dry EFX behavior is bit-exact.
            std::copy_n(in, sampleCount, slot->samples.begin());
        }
#else
        std::copy_n(in, sampleCount, slot->samples.begin());
#endif
    }
    g_inRing.publish();

    // Drain ready wet outputs and select the newest bounded block matching frameCount.
    // Because `out` already holds untouched dry `in`, adding at most one pure-wet block
    // never duplicates, delays, or drops dry game audio; during UI/menu open, only the
    // pre-existing world reverb tail rings out naturally to exact zero.
    const Block* selected = nullptr;
    Block* done = g_outRing.consumerSlot();
    while (done != nullptr) {
        const bool notFuture = done->sequence <= callbackSequence;
        const bool bounded = notFuture &&
            callbackSequence - done->sequence < static_cast<std::uint64_t>(kQueueSlots);
        if (bounded && done->frames == frameCount) {
            selected = done;
        }
        g_outRing.release();
        done = g_outRing.consumerSlot();
    }
    if (selected != nullptr) {
#if !defined(SPZR_NEWER_SUPPORT)
        if (underwaterWetScale > 1.0e-5f) {
            for (std::size_t i = 0; i < sampleCount; ++i) {
                const float wetSample = selected->samples[i] * underwaterWetScale;
                if (wetSample != 0.0f && std::isfinite(wetSample)) {
                    out[i] = softLimit(out[i] + wetSample, 0.88f, 0.99f);
                }
            }
        }
#else
        for (std::size_t i = 0; i < sampleCount; ++i) {
            const float wetSample = selected->samples[i];
            if (wetSample != 0.0f && std::isfinite(wetSample)) {
                out[i] = softLimit(out[i] + wetSample, 0.88f, 0.99f);
            }
        }
#endif
    } else {
        g_dryBlocks.fetch_add(1, std::memory_order_relaxed);
    }
    (void)state;
    return 0;
}

Result createCallback(DspState* state) noexcept {
    if (state == nullptr) return 1;
    state->pluginData = nullptr;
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
    dlclose(library);
    return g_createDsp != nullptr && g_addDsp != nullptr;
}

DspDescription makeMasterDescription() noexcept {
    DspDescription description{};
    description.pluginSdkVersion = kPluginSdkVersion;
    std::strncpy(description.name, "SPZR Master EFX", 31);
    description.version = 1;
    description.numInputBuffers = 1;
    description.numOutputBuffers = 1;
    description.create = &createCallback;
    description.read = &readCallback;
    return description;
}

bool attachDsp(void* system, void* group) noexcept {
    static const DspDescription description = makeMasterDescription();
    if (g_lockDsp != nullptr) g_lockDsp(system);
    void* dsp = nullptr;
    const Result created = g_createDsp(system, &description, &dsp);
    Result added = -1;
    if (created == 0 && dsp != nullptr) added = g_addDsp(group, -1, dsp);
    if (g_unlockDsp != nullptr) g_unlockDsp(system);

    if (created != 0 || added != 0 || dsp == nullptr) {
        if (dsp != nullptr && g_releaseDsp != nullptr) g_releaseDsp(dsp);
        SPZR_LOGW("EFX bridge: master DSP attach failed (create={}, add={})",
                  static_cast<int>(created), static_cast<int>(added));
        return false;
    }
    g_dsp = dsp;
    g_group = group;
    return true;
}

} // namespace

void FmodMasterEfxBridge::observeSystem(void* fmodSystem) noexcept {
    if (fmodSystem != nullptr) g_system = fmodSystem;
}

void FmodMasterEfxBridge::tick(void* fmodSystem, bool reverb, bool echo,
                               float environmentWet) noexcept {
    if (fmodSystem == nullptr) return;
    g_reverb.store(reverb, std::memory_order_relaxed);
    g_echo.store(echo, std::memory_order_relaxed);
    g_wet.store((reverb || echo) && std::isfinite(environmentWet)
                    ? std::clamp(environmentWet, 0.0f, 0.8f) : 0.0f,
                std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_dsp != nullptr) return;

    if (g_system != fmodSystem || g_createDsp == nullptr) {
        g_system = fmodSystem;
        if (!resolveFmod()) return;
    }

    void* library = dlopen("libfmod.so", RTLD_NOW | RTLD_NOLOAD);
    if (library == nullptr) return;
    auto getFormat = reinterpret_cast<GetSoftwareFormatFn>(dlsym(library, kFormatSym));
    auto getMaster = reinterpret_cast<GetMasterGroupFn>(dlsym(library, kMasterSym));
    int rate = 0, speakerMode = 0, rawSpeakers = 0;
    void* group = nullptr;
    const bool formatOk =
        getFormat != nullptr && getFormat(fmodSystem, &rate, &speakerMode, &rawSpeakers) == 0;
    const bool masterOk = getMaster != nullptr && getMaster(fmodSystem, &group) == 0 &&
                          group != nullptr;
    dlclose(library);
    if (!formatOk || !masterOk || rate < 8000 || rate > 192000) return;

    if (!g_workerRun.load(std::memory_order_acquire)) {
        if (g_worker.joinable()) g_worker.join();
        g_workerRun.store(true, std::memory_order_release);
        g_sampleRate.store(rate, std::memory_order_release);
        g_inRing.reset();
        g_outRing.reset();
        g_dryOnly.store(true, std::memory_order_release);
        try {
            g_worker = std::thread(workerLoop);
        } catch (...) {
            g_workerRun.store(false, std::memory_order_release);
            SPZR_LOGE("failed to start OpenAL Soft EFX worker thread");
            return;
        }
    }
#if defined(SPZR_HOST_TEST)
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (!g_workerReady.load(std::memory_order_acquire) &&
           g_workerRun.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
#endif
    if (!g_workerReady.load(std::memory_order_acquire)) return;

    if (attachDsp(fmodSystem, group))
        SPZR_LOGI("FMOD master DSP attached to master channel group (rate={} Hz)",
                  static_cast<int>(rate));
}

void FmodMasterEfxBridge::publishAcoustics(const spr::AcousticResult& acoustics) noexcept {
    std::lock_guard<std::mutex> lock(g_acousticsMutex);
    g_acoustics = acoustics;
    g_haveAcoustics = true;
    g_acousticsTime = std::chrono::steady_clock::now();
    g_acousticUpdates.fetch_add(1, std::memory_order_relaxed);
}

void FmodMasterEfxBridge::clearAcoustics() noexcept {
    {
        std::lock_guard<std::mutex> lock(g_acousticsMutex);
        g_acoustics = spr::AcousticResult{};
        g_haveAcoustics = false;
    }
    g_wet.store(0.0f, std::memory_order_relaxed);
    g_roomDecay.store(0.0f, std::memory_order_relaxed);
    g_roomDensity.store(0.0f, std::memory_order_relaxed);
    g_roomGainHF.store(1.0f, std::memory_order_relaxed);
    g_roomShapePending.store(false, std::memory_order_release);
}

void FmodMasterEfxBridge::setUiGateWindowMs(std::uint32_t milliseconds) noexcept {
    g_uiGateWindowNs.store(static_cast<std::uint64_t>(milliseconds) * 1'000'000ULL,
                           std::memory_order_relaxed);
}

void FmodMasterEfxBridge::publishRoomShape(float decaySeconds, float density,
                                           float gainHF) noexcept {
    const bool valid = std::isfinite(decaySeconds) && decaySeconds > 0.0f &&
                       std::isfinite(density) && std::isfinite(gainHF);
    g_roomDecay.store(valid ? std::clamp(decaySeconds, 0.1f, spr::kMaxReverbDecaySeconds) : 0.0f,
                      std::memory_order_relaxed);
    g_roomDensity.store(valid ? std::clamp(density, 0.0f, 1.0f) : 0.0f,
                        std::memory_order_relaxed);
    g_roomGainHF.store(valid ? std::clamp(gainHF, 0.0f, 1.0f) : 1.0f,
                       std::memory_order_relaxed);
    g_roomShapePending.store(true, std::memory_order_release);
    if (valid) g_roomShapes.fetch_add(1, std::memory_order_relaxed);
}

void FmodMasterEfxBridge::stop() noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_dsp != nullptr && g_system != nullptr) {
        if (g_lockDsp != nullptr) g_lockDsp(g_system);
        if (g_removeDsp != nullptr && g_group != nullptr) g_removeDsp(g_group, g_dsp);
        if (g_releaseDsp != nullptr) g_releaseDsp(g_dsp);
        if (g_unlockDsp != nullptr) g_unlockDsp(g_system);
        g_dsp = nullptr;
        g_group = nullptr;
    }
    g_dryOnly.store(true, std::memory_order_release);
    g_workerRun.store(false, std::memory_order_release);
    if (g_worker.joinable()) g_worker.join();
    g_workerReady.store(false, std::memory_order_release);
    g_inRing.reset();
    g_outRing.reset();
    clearAcoustics();
#if !defined(SPZR_NEWER_SUPPORT)
    g_underwaterTarget.store(false, std::memory_order_relaxed);
    g_underwaterFastClear.store(false, std::memory_order_relaxed);
    g_underwaterHeartbeatNs.store(0, std::memory_order_relaxed);
    g_underwaterSubmersion.store(0.0f, std::memory_order_relaxed);
    g_underwaterResetReq.store(true, std::memory_order_release);
    g_underwaterDsp.reset();
    g_appliedPitchRatio.store(1.0f, std::memory_order_relaxed);
#endif
    g_inputPermitted.store(false, std::memory_order_relaxed);
    g_tailActive.store(false, std::memory_order_relaxed);
    g_outputPermission.store(0.0f, std::memory_order_relaxed);
    g_appliedRoomDecay.store(0.0f, std::memory_order_relaxed);
    g_appliedRoomDensity.store(0.0f, std::memory_order_relaxed);
    g_lastReverbSend.store(0.0f, std::memory_order_relaxed);
    g_lastEchoSend.store(0.0f, std::memory_order_relaxed);
    g_uiGateActive.store(false, std::memory_order_relaxed);
    g_uiGateBlocks.store(0, std::memory_order_relaxed);
    g_uiCallbackBypassBlocks.store(0, std::memory_order_relaxed);
    g_uiGateEvaluations.store(0, std::memory_order_relaxed);
    g_uiGateLastDeltaNs.store(0, std::memory_order_relaxed);
    g_processed.store(0, std::memory_order_relaxed);
    g_callbackSequence.store(0, std::memory_order_relaxed);
    g_dryBlocks.store(0, std::memory_order_relaxed);
    g_acousticUpdates.store(0, std::memory_order_relaxed);
    g_failClosedBlocks.store(0, std::memory_order_relaxed);
    g_roomShapes.store(0, std::memory_order_relaxed);
    g_wiredSends.store(0, std::memory_order_relaxed);
    g_wiredEcho.store(false, std::memory_order_relaxed);
    g_wiredReverb.store(false, std::memory_order_relaxed);
}

#if !defined(SPZR_NEWER_SUPPORT)
void FmodMasterEfxBridge::setUnderwaterSubmersion(bool submerged,
                                                  bool immediateClear) noexcept {
    if (submerged) {
        const std::uint64_t nowNs = FmodSourceTap::nowMonotonicNs();
        g_underwaterHeartbeatNs.store(nowNs, std::memory_order_relaxed);
        g_underwaterFastClear.store(false, std::memory_order_relaxed);
        g_underwaterTarget.store(true, std::memory_order_release);
    } else {
        g_underwaterTarget.store(false, std::memory_order_release);
        g_underwaterHeartbeatNs.store(0, std::memory_order_relaxed);
        if (immediateClear) {
            g_underwaterFastClear.store(true, std::memory_order_relaxed);
        }
    }
}

void FmodMasterEfxBridge::clearUnderwater() noexcept {
    setUnderwaterSubmersion(false, true);
}
#endif

bool FmodMasterEfxBridge::attached() noexcept {
    return g_dsp != nullptr;
}

FmodMasterEfxStatus FmodMasterEfxBridge::status() noexcept {
    FmodMasterEfxStatus out;
    out.workerReady = g_workerReady.load(std::memory_order_acquire);
    out.dspAttached = g_dsp != nullptr;
    out.inputPermitted = g_inputPermitted.load(std::memory_order_relaxed);
    out.tailActive = g_tailActive.load(std::memory_order_relaxed);
    out.outputPermission = g_outputPermission.load(std::memory_order_relaxed);
    out.commandedWet = g_wet.load(std::memory_order_relaxed);
    out.appliedRoomDecay = g_appliedRoomDecay.load(std::memory_order_relaxed);
    out.appliedRoomDensity = g_appliedRoomDensity.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_acousticsMutex);
        if (g_haveAcoustics) {
            const auto now = std::chrono::steady_clock::now();
            out.acousticsAgeMs = now >= g_acousticsTime
                ? std::chrono::duration_cast<std::chrono::milliseconds>(
                      now - g_acousticsTime).count()
                : 0;
        }
    }
    out.sampleRate = g_sampleRate.load(std::memory_order_relaxed);
    out.auxiliarySends = g_auxSends.load(std::memory_order_relaxed);
    out.processedBlocks = g_processed.load(std::memory_order_relaxed);
    out.dryOnlyBlocks = g_dryBlocks.load(std::memory_order_relaxed);
    out.queueOverruns = g_inRing.overruns();
    out.acousticUpdates = g_acousticUpdates.load(std::memory_order_relaxed);
    out.failClosedBlocks = g_failClosedBlocks.load(std::memory_order_relaxed);
    out.uiGateBlocks = g_uiGateBlocks.load(std::memory_order_relaxed);
    out.uiCallbackBypassBlocks = g_uiCallbackBypassBlocks.load(std::memory_order_relaxed);
    out.uiGateActive = g_uiGateActive.load(std::memory_order_relaxed);
    out.uiGateEvaluations = g_uiGateEvaluations.load(std::memory_order_relaxed);
    out.uiGateLastDeltaNs = g_uiGateLastDeltaNs.load(std::memory_order_relaxed);
    out.lastReverbSend = g_lastReverbSend.load(std::memory_order_relaxed);
    out.lastEchoSend = g_lastEchoSend.load(std::memory_order_relaxed);
    out.wiredSends = g_wiredSends.load(std::memory_order_relaxed);
    if (PushSourceRenderer::running()) {
        const auto perSource = PushSourceRenderer::status();
        out.perSourceEnabled = perSource.enabled;
        out.perSourceLive = perSource.liveSources;
        out.perSourceRendered = perSource.blocksRendered;
        out.perSourceSuppressed = perSource.blocksSuppressed;
        out.perSourceDropped = perSource.blocksDropped;
    }
    out.echoWired = g_wiredEcho.load(std::memory_order_relaxed);
    out.reverbWired = g_wiredReverb.load(std::memory_order_relaxed);
#if !defined(SPZR_NEWER_SUPPORT)
    out.appliedPitchRatio = g_appliedPitchRatio.load(std::memory_order_relaxed);
    out.underwaterSubmersion = g_underwaterSubmersion.load(std::memory_order_relaxed);
    out.underwaterActive = out.underwaterSubmersion > 0.05f;
#endif
    return out;
}

} // namespace sprbedrock::audio
