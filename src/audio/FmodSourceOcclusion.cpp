// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "audio/FmodSourceOcclusion.hpp"
#include "audio/FmodChannelTap.hpp"
#include "audio/FmodSourceTap.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>
#include <mutex>

#include "audio/DopplerMath.hpp"
#include "spr/AirAbsorption.hpp"
#include "spr/CornerSoundPath.hpp"
#include "spr/ReflectionMotionGuard.hpp"
#include "spr/SourceRayBudget.hpp"
#include "spr/SourceReflectionPaths.hpp"
#include "spr/SourceScheduling.hpp"
#include "audio/FmodDspAbi.hpp"
#include "audio/FmodLookup.hpp"
#include "spzr/Log.hpp"

namespace sprbedrock::audio {
namespace {

using fmodabi::DspDescription;
using fmodabi::DspState;
using Result = fmodabi::Result;

struct FmodVector {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

// Tripled 48 -> 144 on request: occlusion/doppler slot ceiling. Past it,
// attach returns false and the extra sound gets no muffle/doppler updates at
// all (the "all N active source slots in use" warning). Eval cost stays
// budget-gated per frame, so a bigger table only means more candidates, not
// more rays.
constexpr std::size_t kMaxSources = 144;
constexpr int kMaxFilterChannels = 8;
constexpr std::uint32_t kPluginSdkVersion = 110;
constexpr float kTwoPi = 6.28318530718f;
// Cascaded 2-pole matched one-pole LPF -3 dB compensation: 1 / sqrt(sqrt(2) - 1).
constexpr float kTwoPoleCornerCompensation = 1.55377397f;

// Fallback DSP pitch-shifter ring sizes (used only when ChannelControl::setPitch is
// unavailable; untouched on normal FMOD runtimes where setPitch drives the native
// channel resampler directly).
constexpr std::size_t kDopplerRingFrames = 2048;
constexpr std::size_t kDopplerRingMask = kDopplerRingFrames - 1u;
constexpr float kDopplerGrainFrames = 512.0f;

// Occlusion target smoothing (mixer thread, per DSP block).
//
// The game thread publishes a new target every 3 frames (~20 Hz on a 60 Hz client),
// but those targets come from a raycast that is deliberately *binary per wall*: one
// 1-block-thick door frame, stair, slab, fence post, or leaf edge entering the
// sightline flips a whole traversal from "clear" to "+1 wall", and the perceptual
// lowpass curve below turns that single step into a ~19 dB HF drop plus a gain step.
// Ramping that over one 512-frame block (~10.7 ms) is a click, which is exactly the
// "sometimes it is not smooth and weird" artifact when a sound comes around a corner.
//
// The previous code also ramped between two *unsmoothed* block targets, so the ramp
// direction reversed at every publish and the filter saw the raw 20 Hz staircase.
//
// Both are fixed here: an exponential slew on the targets themselves (asymmetric -
// occlusion that deepens is allowed to arrive a touch faster than it opens, which
// reads as a wall being stepped behind rather than a filter sweeping), and a per-block
// linear ramp to the slewed value so the mixer never sees a discontinuity.
constexpr float kOcclusionCloseTauSec = 0.075f;  // blocked: ~95% inside 220 ms
constexpr float kOcclusionOpenTauSec = 0.115f;   // unblocked: ~95% inside 340 ms
constexpr float kOcclusionCutoffTauSec = 0.095f; // shelf, slightly slower than gain
// Opening all the way to a clear line of sight is the one case that should feel
// immediate: the listener has walked out from behind the wall and the sound should just
// be clear. A slow release here is also what kept the slot from returning to bit-exact
// dry passthrough (the 2-pole filter stays engaged until cutoff > 0.9995, and at low
// sample rates a merely-near-unity cutoff is still audibly filtered), so a fully open
// target converges fast instead of asymptotically.
constexpr float kOcclusionSnapOpenTauSec = 0.030f; // clear line of sight: ~95% in 90 ms
// Gain/cutoff target differences are not evidence of a teleport: a newly detected wall
// can legitimately move broadband gain from unity to nearly zero. Always slew these
// acoustic targets; position/slot lifecycle handles source teleports separately.

using CreateDspFn = Result (*)(void* system, const DspDescription*, void** out);
using AddDspFn = Result (*)(void* channelControl, int index, void* dsp);
using RemoveDspFn = Result (*)(void* channelControl, void* dsp);
using ReleaseDspFn = Result (*)(void* dsp);
using LockDspFn = Result (*)(void* system);
using UnlockDspFn = Result (*)(void* system);
using IsPlayingFn = Result (*)(void* channelControl, bool* isPlaying);
using GetPausedFn = Result (*)(void* channelControl, bool* paused);
using GetSoftwareFormatFn = Result (*)(void* system, int* sampleRate, int* speakerMode, int* numRaw);
using SetPitchFn = Result (*)(void* channelControl, float pitch);
using GetPitchFn = Result (*)(void* channelControl, float* pitch);
using Get3DAttributesFn = Result (*)(void* channelControl, FmodVector* pos, FmodVector* vel);

constexpr const char* kCreateDspSym = "_ZN4FMOD6System9createDSPEPK20FMOD_DSP_DESCRIPTIONPPNS_3DSPE";
constexpr const char* kAddDspSym = "_ZN4FMOD14ChannelControl6addDSPEiPNS_3DSPE";
constexpr const char* kRemoveDspSym = "_ZN4FMOD14ChannelControl9removeDSPEPNS_3DSPE";
constexpr const char* kReleaseDspSym = "_ZN4FMOD3DSP7releaseEv";
constexpr const char* kLockSym = "_ZN4FMOD6System7lockDSPEv";
constexpr const char* kUnlockSym = "_ZN4FMOD6System9unlockDSPEv";
constexpr const char* kIsPlayingSym = "_ZN4FMOD14ChannelControl9isPlayingEPb";
constexpr const char* kGetPausedSym = "_ZN4FMOD14ChannelControl9getPausedEPb";
constexpr const char* kGetFormatSym = "_ZN4FMOD6System17getSoftwareFormatEPiP16FMOD_SPEAKERMODES1_";
constexpr const char* kSetPitchSym = "_ZN4FMOD14ChannelControl8setPitchEf";
constexpr const char* kGetPitchSym = "_ZN4FMOD14ChannelControl8getPitchEPf";
constexpr const char* kGet3DAttrSym = "_ZN4FMOD14ChannelControl15get3DAttributesEP11FMOD_VECTORS2_";

struct Slot {
    Slot() = default;
    Slot(const Slot&) = delete;
    Slot& operator=(const Slot&) = delete;

    void reset() noexcept {
        active.store(false, std::memory_order_release);
        channel = nullptr;
        dsp = nullptr;
        sourceX.store(0.0f, std::memory_order_relaxed);
        sourceY.store(0.0f, std::memory_order_relaxed);
        sourceZ.store(0.0f, std::memory_order_relaxed);
        hasPosition.store(false, std::memory_order_release);
        needsInitialEval.store(false, std::memory_order_release);
        targetGain.store(1.0f, std::memory_order_release);
        targetCutoff.store(1.0f, std::memory_order_release);
        lastTargetChangeSec = 0.0;
        dspDopplerRatio.store(1.0f, std::memory_order_release);
        velTracker.reset();
        explicitVel = {};
        hasExplicitVel = false;
        lastExplicitVelTime = 0.0;
        basePitch = 1.0f;
        lastAppliedPitch = 1.0f;
        smoothedDoppler = 1.0f;
        lastDopplerTime = 0.0;
        basePitchCaptured = false;
        pitchModified = false;
        currentGain = 1.0f;
        currentCutoff = 1.0f;
        slewedGain = 1.0f;
        slewedCutoff = 1.0f;
        sampleRate.store(48000, std::memory_order_relaxed);
        hasRendered = false;
        filterPrimed = false;
        for (int c = 0; c < kMaxFilterChannels; ++c) {
            filterS1[c] = 0.0f;
            filterS2[c] = 0.0f;
            lastDry[c] = 0.0f;
        }
        dopplerPrimed = false;
        dopplerWrite = 0;
        dopplerPhase = 0.0f;
        currentDspDoppler = 1.0f;
        rtRedirected = false;
        rtX = rtY = rtZ = 0.0f;
        cornerValid = false;
        cornerSmoothing = false;
        cornerTime = 0.0;
        reflectionValid = false;
        reflectionGuard = {};
        budgetDeferrals = 0;
    }

    std::atomic<bool> active{false};
    void* channel{nullptr};
    void* dsp{nullptr};
    std::atomic<float> sourceX{0.0f}, sourceY{0.0f}, sourceZ{0.0f};
    std::atomic<bool> hasPosition{false};
    std::atomic<bool> needsInitialEval{false};
    std::atomic<float> targetGain{1.0f};
    // Device diagnostic: when the published occlusion targets last changed
    // (seconds). Together with budgetDeferrals this names the "muffle
    // persists" failure: targets held while evals defer = stale DSP; targets
    // changing while the player still hears muffle = the measurement itself
    // sees blocked geometry (shape/door-seal path).
    double lastTargetChangeSec = 0.0;
    std::atomic<float> targetCutoff{1.0f};
    std::atomic<float> dspDopplerRatio{1.0f};

    // Game-thread / g_mutex state for kinematics and Doppler pitch control.
    doppler::VelocityTracker velTracker{};
    spr::Vec3 explicitVel{};
    bool hasExplicitVel{false};
    double lastExplicitVelTime{0.0};
    float basePitch{1.0f};
    float lastAppliedPitch{1.0f};
    float smoothedDoppler{1.0f};
    double lastDopplerTime{0.0};
    bool basePitchCaptured{false};
    bool pitchModified{false};
    bool rtRedirected{false};
    float rtX{0.0f}, rtY{0.0f}, rtZ{0.0f};
    bool cornerValid{false};
    bool cornerSmoothing{false};
    spr::Vec3 cornerBend{}, cornerSource{}, cornerListener{};
    float cornerTransmission{0.0f};
    double cornerTime{0.0};
    spr::SourceReflectionPaths reflection{};
    spr::Vec3 reflectionSource{}, reflectionListener{};
    double reflectionTime{0.0};
    bool reflectionValid{false};
    // Freshness/movement guard consumed by channelReflection(); published
    // together with every reflection measurement (M5).
    spr::ReflectionMotionGuard reflectionGuard{};
    // Consecutive updates this source was skipped by SourceRayBudget
    // exhaustion; feeds the bounded fairness boost in SourceScheduling.
    std::uint8_t budgetDeferrals{0};

    // Mixer-thread-only DSP state (initialized before addDSP, never touched concurrently).
    float currentGain{1.0f};
    float currentCutoff{1.0f};
    // Slewed targets: the value the per-block linear ramp is heading for. Distinct from
    // currentGain/currentCutoff (where the ramp actually is) so a new 20 Hz publish
    // redirects an in-flight ramp instead of restarting it from an unsmoothed step.
    float slewedGain{1.0f};
    float slewedCutoff{1.0f};
    std::atomic<int> sampleRate{48000};
    bool hasRendered{false};
    bool filterPrimed{false};
    float filterS1[kMaxFilterChannels]{};
    float filterS2[kMaxFilterChannels]{};
    float lastDry[kMaxFilterChannels]{};

    // Mixer-thread-only dual-grain fractional delay state (fallback when setPitch absent).
    bool dopplerPrimed{false};
    std::size_t dopplerWrite{0};
    float dopplerPhase{0.0f};
    float currentDspDoppler{1.0f};
    float dopplerRing[kDopplerRingFrames][2]{};
};

std::mutex g_mutex;
std::array<Slot, kMaxSources> g_slots{};
struct RtRedirectEntry {
    std::atomic<void*> channel{nullptr};
    std::atomic<bool> active{false};
    std::atomic<float> x{0.0f}, y{0.0f}, z{0.0f};
};
std::array<RtRedirectEntry, kMaxSources> g_rtRedirects{};
std::atomic<std::uint32_t> g_rtActiveRedirects{0};
std::atomic<std::uint64_t> g_rtRaycasts{0};
// M1/M2 diagnostics only: not an audio authorization or effect send.
std::atomic<std::uint64_t> g_rtSourceReflectionSamples{0};
std::atomic<std::uint64_t> g_rtEarlyReturns{0};
std::atomic<std::uint64_t> g_rtLateReturns{0};
std::atomic<std::uint64_t> g_rtReflectedEvaluations{0};
std::atomic<std::uint64_t> g_rtPositionWrites{0};
std::atomic<std::uint64_t> g_rtSet3DRedirects{0};
// Bumped when the bound game region/world changes. Cached per-source
// reflection measurements must not survive an A -> B region transition.
// Starts at 1 so a stored epoch of 0 is never mistaken for a live world.
std::atomic<std::uint64_t> g_worldEpoch{1};
std::atomic<float> g_rtLastOffsetMeters{0.0f};
std::atomic<float> g_rtLastSourceX{0.0f}, g_rtLastSourceY{0.0f}, g_rtLastSourceZ{0.0f};
std::atomic<float> g_rtLastReflectedX{0.0f}, g_rtLastReflectedY{0.0f},
    g_rtLastReflectedZ{0.0f};
Slot* g_pendingSlot = nullptr;

std::atomic<bool> g_armed{false};
std::atomic<float> g_listenerX{0.0f}, g_listenerY{0.0f}, g_listenerZ{0.0f};
std::atomic<float> g_listenerVx{0.0f}, g_listenerVy{0.0f}, g_listenerVz{0.0f};
std::atomic<double> g_listenerTimeSec{0.0};

std::atomic<std::uint64_t> g_processed{0};
std::atomic<std::uint64_t> g_evaluated{0};
std::atomic<std::uint64_t> g_dopplerUpdates{0};
std::atomic<float> g_lastGain{1.0f};
std::atomic<float> g_lastCutoff{1.0f};
std::atomic<float> g_lastDopplerPitch{1.0f};
std::atomic<bool> g_pitchAvailable{false};
std::atomic<bool> g_forceDspDoppler{false};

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
SetPitchFn g_setPitch = nullptr;
GetPitchFn g_getPitch = nullptr;
Get3DAttributesFn g_get3DAttr = nullptr;
int g_systemSampleRate = 48000;
bool g_warnedFull = false;
std::uint32_t g_attachLogCount = 0;

float matchedPoleCoeff(float cutoffNorm, float sr) noexcept {
    if (cutoffNorm >= 0.9995f) return 1.0f;
    const float fcHz = std::clamp(cutoffNorm, 0.010f, 1.0f) * 20000.0f;
    const float f1Hz = std::min(fcHz * kTwoPoleCornerCompensation, sr * 0.46f);
    const float a = 1.0f - std::exp(-kTwoPi * f1Hz / sr);
    return std::clamp(a, 0.001f, 1.0f);
}

float readDopplerHermiteLinear(const Slot& slot, float delaySamples, int ch) noexcept {
    const float clamped =
        std::clamp(delaySamples, 1.0f, static_cast<float>(kDopplerRingFrames - 4u));
    const float readPos =
        static_cast<float>(slot.dopplerWrite) - clamped +
        static_cast<float>(kDopplerRingFrames);
    const auto idx0 = static_cast<std::size_t>(readPos);
    const float frac = readPos - static_cast<float>(idx0);
    const float s0 = slot.dopplerRing[idx0 & kDopplerRingMask][ch];
    const float s1 = slot.dopplerRing[(idx0 + 1u) & kDopplerRingMask][ch];
    return s0 + (s1 - s0) * frac;
}

// DSP read callback: runs on FMOD's mixer thread. Zero allocation, zero locks,
// zero world access, zero logging. Strictly immune to NaN/Inf/subnormal poisoning.
inline float finiteSample(float x) noexcept {
    return std::isfinite(x) ? x : 0.0f;
}

Result readCallback(DspState* state, float* in, float* out, unsigned int frames,
                    int channels, int* outChannels) noexcept {
    if (out == nullptr || channels <= 0) return 1;
    if (outChannels != nullptr) *outChannels = channels;
    if (frames == 0) return 0;

    const std::size_t nframes = static_cast<std::size_t>(frames);
    const std::size_t nchannels = static_cast<std::size_t>(channels);
    if (nframes > std::numeric_limits<std::size_t>::max() / nchannels ||
        nframes * nchannels > std::numeric_limits<std::size_t>::max() / sizeof(float)) {
        return 1;
    }
    const std::size_t sampleCount = nframes * nchannels;
    if (in != nullptr && in != out) {
        std::memmove(out, in, sampleCount * sizeof(float));
    }

    auto* slot = (state != nullptr) ? static_cast<Slot*>(state->pluginData) : nullptr;
    if (slot == nullptr || slot < g_slots.data() || slot >= g_slots.data() + kMaxSources) {
        return 0;
    }
    if (!slot->active.load(std::memory_order_acquire)) {
        return 0;
    }

    const float rawGain = slot->targetGain.load(std::memory_order_acquire);
    const float rawCutoff = slot->targetCutoff.load(std::memory_order_acquire);
    const float rawDoppler = slot->dspDopplerRatio.load(std::memory_order_acquire);
    const float targetGain =
        std::isfinite(rawGain) ? std::clamp(rawGain, 0.0f, 1.0f) : 1.0f;
    const float targetCutoff =
        std::isfinite(rawCutoff) ? std::clamp(rawCutoff, 0.010f, 1.0f) : 1.0f;
    const float targetDspDoppler = std::isfinite(rawDoppler)
        ? std::clamp(rawDoppler, doppler::kMinPitchRatio, doppler::kMaxPitchRatio)
        : 1.0f;

    // Snap initial gain/cutoff on the very first rendered mix block so newly spawned
    // sounds behind obstacles start already occluded with zero un-occluded pop.
    if (!slot->hasRendered) {
        slot->hasRendered = true;
        slot->currentGain = targetGain;
        slot->currentCutoff = targetCutoff;
        slot->currentDspDoppler = targetDspDoppler;
        slot->slewedGain = targetGain;
        slot->slewedCutoff = targetCutoff;
    }

    // Advance the slewed occlusion targets one mix block. This is where the 20 Hz
    // game-thread staircase becomes a continuous curve: see kOcclusionCloseTauSec.
    {
        const int storedRate = slot->sampleRate.load(std::memory_order_relaxed);
        const float sr = static_cast<float>(storedRate > 0 ? storedRate : 48000);
        const float blockDt = static_cast<float>(frames) / sr;
        const float dt = (std::isfinite(blockDt) && blockDt > 0.0f) ? blockDt : 0.01f;
        const auto slew = [dt](float current, float target, float tau) noexcept {
            if (!std::isfinite(current)) return target;
            const float alpha = 1.0f - std::exp(-dt / tau);
            const float next = current + (target - current) * std::clamp(alpha, 0.0f, 1.0f);
            return std::isfinite(next) ? next : target;
        };
        const bool targetFullyOpen = targetGain >= 1.0f && targetCutoff >= 0.9995f;
        const float openTau = targetFullyOpen ? kOcclusionSnapOpenTauSec
                                              : kOcclusionOpenTauSec;
        const float gainTau = targetGain < slot->slewedGain ? kOcclusionCloseTauSec : openTau;
        const float cutoffTau = targetFullyOpen ? kOcclusionSnapOpenTauSec
                                                : kOcclusionCutoffTauSec;
        slot->slewedGain = slew(slot->slewedGain, targetGain, gainTau);
        slot->slewedCutoff = slew(slot->slewedCutoff, targetCutoff, cutoffTau);
        // Once the ramp has fully settled on unity, resume the bit-exact dry passthrough.
        if (targetGain >= 1.0f && targetCutoff >= 0.9995f &&
            slot->slewedGain > 0.9995f && slot->slewedCutoff > 0.9995f) {
            slot->slewedGain = 1.0f;
            slot->slewedCutoff = 1.0f;
        }
    }
    // Everything below ramps toward the slewed value, never toward the raw publish.
    const float slewedGain = slot->slewedGain;
    const float slewedCutoff = slot->slewedCutoff;

    // Optional DSP-level dual-grain Doppler pitch shifter (active only when FMOD's
    // native ChannelControl::setPitch symbol is unavailable).
    const bool needDspDoppler =
        std::abs(targetDspDoppler - 1.0f) > 1.0e-3f ||
        std::abs(slot->currentDspDoppler - 1.0f) > 1.0e-3f;
    if (needDspDoppler) {
        if (!slot->dopplerPrimed) {
            std::memset(slot->dopplerRing, 0, sizeof(slot->dopplerRing));
            slot->dopplerWrite = 0;
            slot->dopplerPhase = 0.0f;
            slot->dopplerPrimed = true;
        }
        const float rStart = slot->currentDspDoppler;
        const float invFrames = 1.0f / static_cast<float>(frames);
        const int pitchCh = std::min(channels, 2);
        for (unsigned int f = 0; f < frames; ++f) {
            const float ratio = rStart + (targetDspDoppler - rStart) *
                                             (static_cast<float>(f + 1u) * invFrames);
            const std::size_t base = static_cast<std::size_t>(f) * static_cast<std::size_t>(channels);
            for (int c = 0; c < pitchCh; ++c) {
                slot->dopplerRing[slot->dopplerWrite][c] =
                    finiteSample(out[base + static_cast<std::size_t>(c)]);
            }
            const float phA = std::isfinite(slot->dopplerPhase) ? slot->dopplerPhase : 0.0f;
            const float phB = phA >= 0.5f ? (phA - 0.5f) : (phA + 0.5f);
            // Raised-cosine complementary crossfade: winA + winB == 1 identically.
            const float winA = 0.5f - 0.5f * std::cos(kTwoPi * phA);
            const float winB = 1.0f - winA;
            const float delayA = 4.0f + phA * kDopplerGrainFrames;
            const float delayB = 4.0f + phB * kDopplerGrainFrames;
            for (int c = 0; c < pitchCh; ++c) {
                const float yA = readDopplerHermiteLinear(*slot, delayA, c);
                const float yB = readDopplerHermiteLinear(*slot, delayB, c);
                out[base + static_cast<std::size_t>(c)] = finiteSample(winA * yA + winB * yB);
            }
            slot->dopplerWrite = (slot->dopplerWrite + 1u) & kDopplerRingMask;
            float nextPhase = phA + (1.0f - ratio) / kDopplerGrainFrames;
            if (!std::isfinite(nextPhase)) {
                nextPhase = 0.0f;
            } else {
                nextPhase -= std::floor(nextPhase);
            }
            slot->dopplerPhase = nextPhase;
        }
        slot->currentDspDoppler = targetDspDoppler;
    } else {
        slot->currentDspDoppler = 1.0f;
        slot->dopplerPrimed = false;
    }

    const int filtCh = std::min(channels, kMaxFilterChannels);
    const std::size_t lastFrameBase =
        static_cast<std::size_t>(frames - 1u) * static_cast<std::size_t>(channels);

    // Bit-exact dry passthrough when both gain and lowpass are settled at unity.
    const bool atUnity = std::abs(slewedGain - 1.0f) < 1.0e-4f &&
                         slewedCutoff >= 0.9995f &&
                         std::abs(slot->currentGain - 1.0f) < 1.0e-4f &&
                         slot->currentCutoff >= 0.9995f;
    if (atUnity) {
        slot->currentGain = 1.0f;
        slot->currentCutoff = 1.0f;
        slot->filterPrimed = false;
        for (int c = 0; c < filtCh; ++c) {
            slot->lastDry[c] = finiteSample(out[lastFrameBase + static_cast<std::size_t>(c)]);
        }
        for (std::size_t i = 0; i < sampleCount; ++i) {
            if (!std::isfinite(out[i])) out[i] = 0.0f;
        }
        g_lastGain.store(1.0f, std::memory_order_relaxed);
        g_lastCutoff.store(1.0f, std::memory_order_relaxed);
        g_processed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    // Fast path for volume-only occlusion (lowpass open, gain settled below unity).
    const bool openFilter = slewedCutoff >= 0.9995f && slot->currentCutoff >= 0.9995f;
    if (openFilter && std::abs(slewedGain - slot->currentGain) < 1.0e-4f) {
        for (int c = 0; c < filtCh; ++c) {
            slot->lastDry[c] = finiteSample(out[lastFrameBase + static_cast<std::size_t>(c)]);
        }
        for (std::size_t i = 0; i < sampleCount; ++i) {
            out[i] = finiteSample(out[i]) * slewedGain;
        }
        slot->currentGain = slewedGain;
        slot->currentCutoff = 1.0f;
        slot->filterPrimed = false;
        g_lastGain.store(slewedGain, std::memory_order_relaxed);
        g_lastCutoff.store(1.0f, std::memory_order_relaxed);
        g_processed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    const float gainStart = std::isfinite(slot->currentGain) ? slot->currentGain : slewedGain;
    const float invFrames = 1.0f / static_cast<float>(frames);

    // Smooth per-sample gain-only ramp when lowpass is open.
    if (openFilter) {
        for (int c = 0; c < filtCh; ++c) {
            slot->lastDry[c] = finiteSample(out[lastFrameBase + static_cast<std::size_t>(c)]);
        }
        for (unsigned int f = 0; f < frames; ++f) {
            const float t = static_cast<float>(f + 1u) * invFrames;
            const float gain = gainStart + (slewedGain - gainStart) * t;
            const std::size_t base =
                static_cast<std::size_t>(f) * nchannels;
            for (int c = 0; c < channels; ++c) {
                const std::size_t idx = base + static_cast<std::size_t>(c);
                out[idx] = finiteSample(out[idx]) * gain;
            }
        }
        slot->currentGain = slewedGain;
        slot->currentCutoff = 1.0f;
        slot->filterPrimed = false;
        g_lastGain.store(slewedGain, std::memory_order_relaxed);
        g_lastCutoff.store(1.0f, std::memory_order_relaxed);
        g_processed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    // True cascaded 2-pole matched low-pass filter (-12 dB/oct, critically damped,
    // zero dry high-frequency bleed, exact continuity at cutoff == 1.0, NaN-immune).
    const int storedRate = slot->sampleRate.load(std::memory_order_relaxed);
    const float sr = static_cast<float>(storedRate > 0 ? storedRate : 48000);
    const float prevCut = std::isfinite(slot->currentCutoff) ? slot->currentCutoff : slewedCutoff;
    const float aStart = matchedPoleCoeff(prevCut, sr);
    const float aEnd = matchedPoleCoeff(slewedCutoff, sr);

    if (!slot->filterPrimed) {
        for (int c = 0; c < filtCh; ++c) {
            const float seed = finiteSample(slot->lastDry[c]);
            slot->filterS1[c] = seed;
            slot->filterS2[c] = seed;
        }
        slot->filterPrimed = true;
    } else {
        for (int c = 0; c < filtCh; ++c) {
            if (!std::isfinite(slot->filterS1[c])) slot->filterS1[c] = 0.0f;
            if (!std::isfinite(slot->filterS2[c])) slot->filterS2[c] = 0.0f;
        }
    }

    for (unsigned int f = 0; f < frames; ++f) {
        const float t = static_cast<float>(f + 1u) * invFrames;
        const float gain = gainStart + (slewedGain - gainStart) * t;
        const float a = aStart + (aEnd - aStart) * t;
        const std::size_t base = static_cast<std::size_t>(f) * nchannels;
        for (int c = 0; c < filtCh; ++c) {
            const std::size_t idx = base + static_cast<std::size_t>(c);
            const float dry = finiteSample(out[idx]);
            slot->lastDry[c] = dry;
            float s1 = slot->filterS1[c];
            float s2 = slot->filterS2[c];
            s1 += a * (dry - s1);
            s2 += a * (s1 - s2);
            if (!std::isfinite(s1) || !std::isfinite(s2)) {
                s1 = 0.0f;
                s2 = 0.0f;
            }
            slot->filterS1[c] = s1;
            slot->filterS2[c] = s2;
            out[idx] = s2 * gain;
        }
        for (int c = filtCh; c < channels; ++c) {
            const std::size_t idx = base + static_cast<std::size_t>(c);
            out[idx] = finiteSample(out[idx]) * gain;
        }
    }

    // Flush subnormal filter state tails to zero to avoid denormal stalls.
    for (int c = 0; c < filtCh; ++c) {
        if (!std::isfinite(slot->filterS1[c]) || std::abs(slot->filterS1[c]) < 1.0e-20f)
            slot->filterS1[c] = 0.0f;
        if (!std::isfinite(slot->filterS2[c]) || std::abs(slot->filterS2[c]) < 1.0e-20f)
            slot->filterS2[c] = 0.0f;
        if (!std::isfinite(slot->lastDry[c]) || std::abs(slot->lastDry[c]) < 1.0e-20f)
            slot->lastDry[c] = 0.0f;
    }

    slot->currentGain = slewedGain;
    slot->currentCutoff = slewedCutoff;
    g_lastGain.store(slewedGain, std::memory_order_relaxed);
    g_lastCutoff.store(slewedCutoff, std::memory_order_relaxed);
    g_processed.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

Result createCallback(DspState* state) noexcept {
    if (state == nullptr) return 1;
    state->pluginData = g_pendingSlot;
    return 0;
}

bool resolveFmod() noexcept {
    if (!spzr::audio::fmod_lookup::isModuleLoaded("libfmod.so")) return false;
    auto resolve = [](const char* name) -> void* {
        return spzr::audio::fmod_lookup::resolveModuleSymbol(name, "libfmod.so");
    };
    g_createDsp = reinterpret_cast<CreateDspFn>(resolve(kCreateDspSym));
    g_addDsp = reinterpret_cast<AddDspFn>(resolve(kAddDspSym));
    g_removeDsp = reinterpret_cast<RemoveDspFn>(resolve(kRemoveDspSym));
    g_releaseDsp = reinterpret_cast<ReleaseDspFn>(resolve(kReleaseDspSym));
    g_lockDsp = reinterpret_cast<LockDspFn>(resolve(kLockSym));
    g_unlockDsp = reinterpret_cast<UnlockDspFn>(resolve(kUnlockSym));
    g_isPlaying = reinterpret_cast<IsPlayingFn>(resolve(kIsPlayingSym));
    g_getPaused = reinterpret_cast<GetPausedFn>(resolve(kGetPausedSym));
    g_getFormat = reinterpret_cast<GetSoftwareFormatFn>(resolve(kGetFormatSym));
    g_setPitch = reinterpret_cast<SetPitchFn>(resolve(kSetPitchSym));
    g_getPitch = reinterpret_cast<GetPitchFn>(resolve(kGetPitchSym));
    g_get3DAttr = reinterpret_cast<Get3DAttributesFn>(resolve(kGet3DAttrSym));
    g_pitchAvailable.store(g_setPitch != nullptr, std::memory_order_relaxed);
    return g_createDsp != nullptr && g_addDsp != nullptr;
}

void restoreSlotPitchLocked(Slot& slot, bool channelStillValid) noexcept {
    slot.dspDopplerRatio.store(1.0f, std::memory_order_release);
    if (slot.pitchModified && channelStillValid && slot.channel != nullptr &&
        g_setPitch != nullptr) {
        bool gameOverrode = false;
        if (g_getPitch != nullptr) {
            float cur = 0.0f;
            if (g_getPitch(slot.channel, &cur) == 0 && std::isfinite(cur) &&
                std::abs(cur - slot.lastAppliedPitch) > 0.008f) {
                gameOverrode = true;
                slot.basePitch = cur;
            }
        }
        if (!gameOverrode) {
            const float safePitch = (std::isfinite(slot.basePitch) && slot.basePitch > 0.05f &&
                                     slot.basePitch <= 8.0f)
                ? slot.basePitch
                : 1.0f;
            slot.basePitch = safePitch;
            g_setPitch(slot.channel, safePitch);
        }
    }
    slot.pitchModified = false;
    slot.lastAppliedPitch = slot.basePitch;
    slot.smoothedDoppler = 1.0f;
}

void applySlotDopplerLocked(Slot& slot, float ratio) noexcept {
    const float clamped =
        std::clamp(ratio, doppler::kMinPitchRatio, doppler::kMaxPitchRatio);

    if (g_setPitch == nullptr || g_forceDspDoppler.load(std::memory_order_relaxed)) {
        slot.dspDopplerRatio.store(clamped, std::memory_order_release);
        if (std::abs(clamped - 1.0f) >= 1.0e-3f) {
            g_dopplerUpdates.fetch_add(1, std::memory_order_relaxed);
            g_lastDopplerPitch.store(clamped, std::memory_order_relaxed);
        }
        return;
    }

    slot.dspDopplerRatio.store(1.0f, std::memory_order_release);
    if (slot.channel == nullptr) return;

    // Wait while a brand-new channel is still paused so Minecraft can finish applying
    // its initial per-sound random pitch before we snapshot basePitch.
    if (g_getPaused != nullptr) {
        bool paused = false;
        if (g_getPaused(slot.channel, &paused) == 0 && paused) return;
    }

    if (std::abs(clamped - 1.0f) < 1.0e-3f) {
        if (slot.pitchModified) {
            restoreSlotPitchLocked(slot, /*channelStillValid=*/true);
            g_lastDopplerPitch.store(1.0f, std::memory_order_relaxed);
        }
        return;
    }

    if (g_getPitch != nullptr) {
        float cur = 1.0f;
        if (g_getPitch(slot.channel, &cur) == 0 && std::isfinite(cur) &&
            cur >= 0.05f && cur <= 8.0f) {
            if (!slot.basePitchCaptured || !slot.pitchModified) {
                slot.basePitch = cur;
                slot.lastAppliedPitch = cur;
                slot.basePitchCaptured = true;
            } else if (std::abs(cur - slot.lastAppliedPitch) > 0.008f) {
                // Game dynamically adjusted this channel's pitch (e.g. accelerating
                // minecart or elytra wind); adopt the new game pitch as our baseline.
                slot.basePitch = cur;
            }
        }
    } else if (!slot.basePitchCaptured) {
        slot.basePitch = 1.0f;
        slot.lastAppliedPitch = 1.0f;
        slot.basePitchCaptured = true;
    }

    const float desired = std::clamp(slot.basePitch * clamped, 0.10f, 4.0f);
    if (!slot.pitchModified || std::abs(desired - slot.lastAppliedPitch) > 8.0e-4f) {
        if (g_setPitch(slot.channel, desired) == 0) {
            slot.lastAppliedPitch = desired;
            slot.pitchModified = true;
            g_dopplerUpdates.fetch_add(1, std::memory_order_relaxed);
            g_lastDopplerPitch.store(clamped, std::memory_order_relaxed);
        }
    }
}

void recordSlotKinematicsLocked(Slot& slot, spr::Vec3 position, spr::Vec3 velocity,
                                bool hasExplicitVelocity, double nowSeconds) noexcept {
    if (!doppler::finiteVec(position)) return;
    const bool hadPos = slot.hasPosition.load(std::memory_order_relaxed);
    slot.sourceX.store(static_cast<float>(position.x), std::memory_order_relaxed);
    slot.sourceY.store(static_cast<float>(position.y), std::memory_order_relaxed);
    slot.sourceZ.store(static_cast<float>(position.z), std::memory_order_relaxed);
    slot.hasPosition.store(true, std::memory_order_release);
    if (!hadPos) {
        slot.needsInitialEval.store(true, std::memory_order_release);
    }

    if (std::isfinite(nowSeconds) && nowSeconds > 0.0) {
        slot.velTracker.observe(position, nowSeconds, doppler::kMaxSourceSpeed);
    }
    if (hasExplicitVelocity && doppler::finiteVec(velocity)) {
        const double speedSq = velocity.lengthSquared();
        if (speedSq > 1.0e-4 &&
            speedSq <= doppler::kMaxSourceSpeed * doppler::kMaxSourceSpeed * 4.0) {
            slot.explicitVel = doppler::clampSpeed(velocity, doppler::kMaxSourceSpeed);
            slot.hasExplicitVel = true;
            slot.lastExplicitVelTime = nowSeconds;
        } else if (speedSq <= 1.0e-4 && slot.hasExplicitVel &&
                   nowSeconds > 0.0 && (nowSeconds - slot.lastExplicitVelTime) > 0.05) {
            slot.explicitVel = {};
            slot.hasExplicitVel = false;
        }
    }
}

void refreshSlotFromFmod3DLocked(Slot& slot, double nowSeconds) noexcept {
    if (g_get3DAttr == nullptr || slot.channel == nullptr) return;
    FmodVector pos{};
    FmodVector vel{};
    if (g_get3DAttr(slot.channel, &pos, &vel) != 0) return;
    const spr::Vec3 p{pos.x, pos.y, pos.z};
    const spr::Vec3 v{vel.x, vel.y, vel.z};
    if (!doppler::finiteVec(p)) return;
    const bool hadPos = slot.hasPosition.load(std::memory_order_relaxed);
    const spr::Vec3 prev{slot.sourceX.load(std::memory_order_relaxed),
                         slot.sourceY.load(std::memory_order_relaxed),
                         slot.sourceZ.load(std::memory_order_relaxed)};
    const bool moved = !hadPos || (p - prev).lengthSquared() > 1.0e-4;
    const bool nonZeroVel = doppler::finiteVec(v) && v.lengthSquared() > 1.0e-4;
    if (moved || nonZeroVel) {
        recordSlotKinematicsLocked(slot, p, v, nonZeroVel, nowSeconds);
    }
}

spr::Vec3 currentSlotVelocityLocked(Slot& slot, double nowSeconds) noexcept {
    if (slot.hasExplicitVel) {
        if (!std::isfinite(nowSeconds) || nowSeconds <= 0.0 ||
            slot.lastExplicitVelTime <= 0.0 ||
            (nowSeconds - slot.lastExplicitVelTime) <= 1.50) {
            return slot.explicitVel;
        }
        slot.hasExplicitVel = false;
        slot.explicitVel = {};
    }
    if (std::isfinite(nowSeconds) && nowSeconds > 0.0) {
        return slot.velTracker.decayIfIdle(nowSeconds);
    }
    return slot.velTracker.velocity();
}

void clearRtRedirect(void* channel) noexcept {
    if (channel == nullptr) return;
    for (auto& entry : g_rtRedirects) {
        if (entry.channel.load(std::memory_order_acquire) != channel) continue;
        const bool wasActive = entry.active.exchange(false, std::memory_order_acq_rel);
        if (wasActive) g_rtActiveRedirects.fetch_sub(1, std::memory_order_relaxed);
        entry.channel.store(nullptr, std::memory_order_release);
    }
}

void publishRtRedirect(std::size_t index, void* channel, bool active,
                       spr::Vec3 position) noexcept {
    if (index >= g_rtRedirects.size()) return;
    auto& entry = g_rtRedirects[index];
    if (!active || !doppler::finiteVec(position)) {
        const bool wasActive = entry.active.exchange(false, std::memory_order_acq_rel);
        if (wasActive) g_rtActiveRedirects.fetch_sub(1, std::memory_order_relaxed);
        entry.channel.store(channel, std::memory_order_release);
        return;
    }
    entry.x.store(static_cast<float>(position.x), std::memory_order_relaxed);
    entry.y.store(static_cast<float>(position.y), std::memory_order_relaxed);
    entry.z.store(static_cast<float>(position.z), std::memory_order_relaxed);
    entry.channel.store(channel, std::memory_order_release);
    const bool wasActive = entry.active.exchange(true, std::memory_order_acq_rel);
    if (!wasActive) g_rtActiveRedirects.fetch_add(1, std::memory_order_relaxed);
}

void retireSlotLocked(Slot& slot, bool channelStillValid) noexcept {
    restoreSlotPitchLocked(slot, channelStillValid);
    if (slot.rtRedirected && channelStillValid && slot.channel != nullptr) {
        FmodSourceTap::applyRtAudioPosition(
            slot.channel, slot.sourceX.load(std::memory_order_relaxed),
            slot.sourceY.load(std::memory_order_relaxed),
            slot.sourceZ.load(std::memory_order_relaxed));
    }
    clearRtRedirect(slot.channel);
    if (g_lockDsp != nullptr && g_system != nullptr) g_lockDsp(g_system);
    slot.active.store(false, std::memory_order_release);
    if (channelStillValid && slot.channel != nullptr && slot.dsp != nullptr &&
        g_removeDsp != nullptr) {
        g_removeDsp(slot.channel, slot.dsp);
    }
    if (slot.dsp != nullptr && g_releaseDsp != nullptr) {
        g_releaseDsp(slot.dsp);
    }
    slot.reset();
    if (g_unlockDsp != nullptr && g_system != nullptr) g_unlockDsp(g_system);
}

// Reaps finished one-shot FMOD channels so source slots recycle cleanly instead of
// saturating after a burst of sounds. Caller holds g_mutex.
void reapFinishedLocked() noexcept {
    if (g_isPlaying == nullptr || g_system == nullptr) return;
    for (Slot& slot : g_slots) {
        if (slot.channel == nullptr) continue;
        bool playing = false;
        const Result playRes = g_isPlaying(slot.channel, &playing);
        if (playRes == 0 && playing) continue;
        if (playRes == 0 && g_getPaused != nullptr) {
            bool paused = false;
            if (g_getPaused(slot.channel, &paused) == 0 && paused) continue;
        }
        retireSlotLocked(slot, playRes == 0);
    }
}

std::size_t slotFor(void* channel) noexcept {
    for (std::size_t i = 0; i < kMaxSources; ++i) {
        if (g_slots[i].channel == channel) return i;
    }
    return kMaxSources;
}

DspDescription makeDescription() noexcept {
    DspDescription description{};
    description.pluginSdkVersion = kPluginSdkVersion;
    std::strncpy(description.name, "SPZR Source Occlusion", 31);
    description.version = 2;
    description.numInputBuffers = 1;
    description.numOutputBuffers = 1;
    description.create = &createCallback;
    description.read = &readCallback;
    return description;
}

bool attachImpl(void* fmodSystem, void* channel, bool allowLog,
                bool replaceExisting) noexcept {
    if (fmodSystem == nullptr || channel == nullptr) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_system != fmodSystem || g_createDsp == nullptr) {
        if (g_system != nullptr && g_system != fmodSystem) {
            // Prior FMOD::System was replaced: drop stale slots without calling into it.
            for (Slot& s : g_slots) {
                clearRtRedirect(s.channel);
                s.reset();
            }
        }
        g_system = fmodSystem;
        if (!resolveFmod()) {
            if (allowLog) SPZR_LOGW("source occlusion: FMOD DSP exports unresolved");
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

    const std::size_t existing = slotFor(channel);
    if (existing != kMaxSources) {
        if (!replaceExisting) return true;
        // Brand-new playSound reused an earlier handle slot: retire stale DSP cleanly.
        retireSlotLocked(g_slots[existing], /*channelStillValid=*/false);
    }

    std::size_t index = kMaxSources;
    for (std::size_t i = 0; i < kMaxSources; ++i) {
        if (g_slots[i].channel == nullptr) {
            index = i;
            break;
        }
    }
    if (index == kMaxSources) {
        if (allowLog && !g_warnedFull) {
            g_warnedFull = true;
            SPZR_LOGW("source occlusion: all {} active source slots in use "
                      "(further notices suppressed)",
                      kMaxSources);
        }
        return false;
    }

    static const DspDescription description = makeDescription();
    void* dsp = nullptr;
    if (g_lockDsp != nullptr) g_lockDsp(fmodSystem);
    g_pendingSlot = &g_slots[index];
    const Result created = g_createDsp(fmodSystem, &description, &dsp);
    Result added = -1;
    if (created == 0 && dsp != nullptr) {
        Slot& slot = g_slots[index];
        slot.reset();
        publishRtRedirect(index, channel, false, {});
        slot.sampleRate.store(g_systemSampleRate, std::memory_order_relaxed);
        slot.channel = channel;
        slot.dsp = dsp;
        added = g_addDsp(channel, -1, dsp);
        if (added == 0) {
            slot.active.store(true, std::memory_order_release);
        } else {
            clearRtRedirect(channel);
            slot.reset();
        }
    }
    g_pendingSlot = nullptr;
    if (g_unlockDsp != nullptr) g_unlockDsp(fmodSystem);

    if (created != 0 || added != 0 || dsp == nullptr) {
        if (dsp != nullptr && g_releaseDsp != nullptr) g_releaseDsp(dsp);
        constexpr Result kFmodErrChannelStolen = 11;
        constexpr Result kFmodErrInvalidHandle = 30;
        if (allowLog &&
            (created != 0 ||
             (added != kFmodErrChannelStolen && added != kFmodErrInvalidHandle))) {
            SPZR_LOGW("source occlusion: attach failed (create={}, add={})", created, added);
        }
        return false;
    }

    // When adopting an already-playing 3D stream on the game thread (such as a live
    // Jukebox music disc whose initial playSound/set3DAttributes ran earlier), hydrate
    // its current 3D position immediately from FMOD so occlusion evaluates this frame
    // without requiring the sound to be replayed.
    if (!replaceExisting) {
        refreshSlotFromFmod3DLocked(
            g_slots[index], g_listenerTimeSec.load(std::memory_order_relaxed));
    }

    // Chain order is attach order: addDSP(-1) appends at the TAIL, so this DSP is now
    // downstream of everything already on the channel. The channel tap zeroes its output
    // whenever HRTF owns the sound (the renderer returns that audio instead), so a tap
    // that was attached BEFORE us would hand this DSP nothing but silence: with RT audio
    // on, the sound would play unmuffled and without Doppler. The new-channel path
    // attaches occlusion first, so this only does work when adopting a channel that
    // already carries a tap, where the tap is moved back behind this DSP.
    FmodChannelTap::moveToTail(channel);

    if (allowLog && g_attachLogCount < 4) {
        ++g_attachLogCount;
        SPZR_LOGI("source occlusion: DSP attached to channel (rate={} Hz, pitchCtrl={})",
                  g_systemSampleRate, g_setPitch != nullptr);
    }
    return true;
}

} // namespace

bool FmodSourceOcclusion::attach(void* fmodSystem, void* channel) noexcept {
    return attachImpl(fmodSystem, channel, /*allowLog=*/true, /*replaceExisting=*/false);
}

bool FmodSourceOcclusion::attachIfArmed(void* fmodSystem, void* channel) noexcept {
    if (!g_armed.load(std::memory_order_acquire)) return false;
    return attachImpl(fmodSystem, channel, /*allowLog=*/false, /*replaceExisting=*/true);
}

void FmodSourceOcclusion::setArmed(bool armed) noexcept {
    g_armed.store(armed, std::memory_order_release);
}

bool FmodSourceOcclusion::isArmed() noexcept {
    return g_armed.load(std::memory_order_acquire);
}

bool FmodSourceOcclusion::adoptChannel(void* fmodSystem, void* channel) noexcept {
    return attachImpl(fmodSystem, channel, /*allowLog=*/true, /*replaceExisting=*/false);
}

void FmodSourceOcclusion::detach(void* channel) noexcept {
    if (channel == nullptr) return;
    // Fast pre-check avoids taking g_mutex when no active slot exists.
    bool anyActive = false;
    for (const Slot& s : g_slots) {
        if (s.active.load(std::memory_order_relaxed)) {
            anyActive = true;
            break;
        }
    }
    if (!anyActive) return;

    std::lock_guard<std::mutex> lock(g_mutex);
    const std::size_t index = slotFor(channel);
    if (index == kMaxSources) return;
    bool valid = true;
    if (g_isPlaying != nullptr) {
        bool playing = false;
        valid = (g_isPlaying(channel, &playing) == 0);
    }
    retireSlotLocked(g_slots[index], valid);
}

void FmodSourceOcclusion::stop() noexcept {
    g_armed.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(g_mutex);
    for (Slot& slot : g_slots) {
        if (slot.channel == nullptr) continue;
        bool valid = true;
        if (g_isPlaying != nullptr) {
            bool playing = false;
            valid = (g_isPlaying(slot.channel, &playing) == 0);
        }
        retireSlotLocked(slot, valid);
    }
    g_listenerVx.store(0.0f, std::memory_order_relaxed);
    g_listenerVy.store(0.0f, std::memory_order_relaxed);
    g_listenerVz.store(0.0f, std::memory_order_relaxed);
    g_lastGain.store(1.0f, std::memory_order_relaxed);
    g_lastCutoff.store(1.0f, std::memory_order_relaxed);
    g_lastDopplerPitch.store(1.0f, std::memory_order_relaxed);
    g_warnedFull = false;
    g_attachLogCount = 0;
}

void FmodSourceOcclusion::setListenerPosition(spr::Vec3 position) noexcept {
    if (!doppler::finiteVec(position)) return;
    g_listenerX.store(static_cast<float>(position.x), std::memory_order_relaxed);
    g_listenerY.store(static_cast<float>(position.y), std::memory_order_relaxed);
    g_listenerZ.store(static_cast<float>(position.z), std::memory_order_relaxed);
}

void FmodSourceOcclusion::setListenerKinematics(spr::Vec3 position, spr::Vec3 velocity,
                                                double nowSeconds) noexcept {
    setListenerPosition(position);
    const spr::Vec3 v = doppler::clampSpeed(velocity, doppler::kMaxListenerSpeed);
    g_listenerVx.store(static_cast<float>(v.x), std::memory_order_relaxed);
    g_listenerVy.store(static_cast<float>(v.y), std::memory_order_relaxed);
    g_listenerVz.store(static_cast<float>(v.z), std::memory_order_relaxed);
    if (std::isfinite(nowSeconds)) {
        g_listenerTimeSec.store(nowSeconds, std::memory_order_relaxed);
    }
}

void FmodSourceOcclusion::setSourcePosition(void* channel, spr::Vec3 position) noexcept {
    setSourceKinematics(channel, position, {}, /*hasExplicitVelocity=*/false, 0.0);
}

void FmodSourceOcclusion::setSourceKinematics(void* channel, spr::Vec3 position,
                                              spr::Vec3 velocity,
                                              bool hasExplicitVelocity,
                                              double nowSeconds) noexcept {
    if (channel == nullptr || !doppler::finiteVec(position)) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    const std::size_t index = slotFor(channel);
    if (index == kMaxSources) return;
    recordSlotKinematicsLocked(g_slots[index], position, velocity,
                               hasExplicitVelocity, nowSeconds);
}

bool FmodSourceOcclusion::hasPendingInitialOcclusion() noexcept {
    for (const Slot& slot : g_slots) {
        if (slot.active.load(std::memory_order_relaxed) &&
            slot.needsInitialEval.load(std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

void FmodSourceOcclusion::clearOcclusionTargets() noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (Slot& slot : g_slots) {
        if (slot.channel == nullptr) continue;
        slot.targetGain.store(1.0f, std::memory_order_release);
        slot.targetCutoff.store(1.0f, std::memory_order_release);
        slot.needsInitialEval.store(false, std::memory_order_release);
    }
    g_lastGain.store(1.0f, std::memory_order_relaxed);
    g_lastCutoff.store(1.0f, std::memory_order_relaxed);
}

bool FmodSourceOcclusion::channelOcclusion(void* channel, float& gain, float& cutoff) noexcept {
    if (channel == nullptr) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    const std::size_t index = slotFor(channel);
    if (index == kMaxSources) return false;
    gain = g_slots[index].targetGain.load(std::memory_order_acquire);
    cutoff = g_slots[index].targetCutoff.load(std::memory_order_acquire);
    return true;
}

bool FmodSourceOcclusion::channelReflection(void* channel, spr::SourceReflectionPaths& out) noexcept {
    if (!channel) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto index = slotFor(channel);
    if (index == kMaxSources) return false;
    const auto& slot = g_slots[index];
    const double now = g_listenerTimeSec.load(std::memory_order_relaxed);
    const spr::Vec3 source{slot.sourceX.load(std::memory_order_relaxed),
                           slot.sourceY.load(std::memory_order_relaxed),
                           slot.sourceZ.load(std::memory_order_relaxed)};
    const spr::Vec3 listener{g_listenerX.load(std::memory_order_relaxed),
                             g_listenerY.load(std::memory_order_relaxed),
                             g_listenerZ.load(std::memory_order_relaxed)};
    if (!slot.reflectionGuard.current(
            source, listener, now,
            g_worldEpoch.load(std::memory_order_relaxed))) return false;
    out = slot.reflection;
    return true;
}

bool FmodSourceOcclusion::rtAudioRedirectPosition(void* channel, float& x,
                                                        float& y,
                                                        float& z) noexcept {
    if (channel == nullptr) return false;
    for (const auto& entry : g_rtRedirects) {
        if (entry.channel.load(std::memory_order_acquire) != channel ||
            !entry.active.load(std::memory_order_acquire)) continue;
        const float px = entry.x.load(std::memory_order_relaxed);
        const float py = entry.y.load(std::memory_order_relaxed);
        const float pz = entry.z.load(std::memory_order_relaxed);
        if (!std::isfinite(px) || !std::isfinite(py) || !std::isfinite(pz)) return false;
        x = px;
        y = py;
        z = pz;
        g_rtSet3DRedirects.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

void FmodSourceOcclusion::clearRtAudioRedirects() noexcept {
    std::array<std::pair<void*, spr::Vec3>, kMaxSources> restore{};
    std::size_t count = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (std::size_t i = 0; i < g_slots.size(); ++i) {
            Slot& slot = g_slots[i];
            if (slot.channel == nullptr || !slot.rtRedirected) continue;
            restore[count++] = {slot.channel,
                {slot.sourceX.load(std::memory_order_relaxed),
                 slot.sourceY.load(std::memory_order_relaxed),
                 slot.sourceZ.load(std::memory_order_relaxed)}};
            slot.rtRedirected = false;
            slot.rtX = slot.rtY = slot.rtZ = 0.0f;
            publishRtRedirect(i, slot.channel, false, {});
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        const auto& item = restore[i];
        FmodSourceTap::applyRtAudioPosition(item.first,
            static_cast<float>(item.second.x), static_cast<float>(item.second.y),
            static_cast<float>(item.second.z));
    }
}

void FmodSourceOcclusion::notifyWorldChanged() noexcept {
    // Any measurement captured under the previous epoch becomes invalid;
    // channelReflection() compares the stored guard epoch against this value.
    g_worldEpoch.fetch_add(1, std::memory_order_relaxed);
}

void FmodSourceOcclusion::update(const spr::IBlockWorld& world,
                                 const spr::SoundPhysicsConfig& config) noexcept {
    const spr::OcclusionModeFlags modes{
        /*occlusionModule=*/true,
        /*soundOcclusion=*/config.soundOcclusion,
        /*occlusionLowpass=*/config.occlusionLowpass,
        /*occlusionVolume=*/config.occlusionVolume < 0.9999f};
    update(world, config, modes);
}

void FmodSourceOcclusion::update(const spr::IBlockWorld& world,
                                 const spr::SoundPhysicsConfig& config,
                                 spr::OcclusionModeFlags modes,
                                 bool rayDirectionEnabled) noexcept {
    if (!config.enabled) return;

    const spr::Vec3 listener{
        static_cast<double>(g_listenerX.load(std::memory_order_relaxed)),
        static_cast<double>(g_listenerY.load(std::memory_order_relaxed)),
        static_cast<double>(g_listenerZ.load(std::memory_order_relaxed))};
    const double nowSec = g_listenerTimeSec.load(std::memory_order_relaxed);

    struct PendingEval {
        std::size_t slotIndex{0};
        void* channel{nullptr};
        spr::Vec3 source{};
        // Scheduling inputs for the shared SourceRayBudget priority order.
        bool needsInitialEval{false};
        bool usefulOpening{false}; // a corner path was verified recently
        std::uint8_t deferrals{0}; // updates skipped by budget pressure
    };
    std::array<PendingEval, kMaxSources> work{};
    std::size_t workCount = 0;
    std::array<PendingEval, kMaxSources> restore{};
    std::size_t restoreCount = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        reapFinishedLocked();
        for (std::size_t i = 0; i < kMaxSources; ++i) {
            Slot& slot = g_slots[i];
            if (slot.channel == nullptr) continue;
            // RT Audio disable takes effect even in the fast no-occlusion path.
            if (!rayDirectionEnabled) {
                slot.reflectionValid = false;
                slot.reflectionGuard = {};
            }
            if (!rayDirectionEnabled && !slot.rtRedirected)
                refreshSlotFromFmod3DLocked(slot, nowSec);
            if (!modes.anyEnabled() && !rayDirectionEnabled) {
                if (slot.rtRedirected) {
                    restore[restoreCount++] = PendingEval{
                        i, slot.channel,
                        {static_cast<double>(slot.sourceX.load(std::memory_order_relaxed)),
                         static_cast<double>(slot.sourceY.load(std::memory_order_relaxed)),
                         static_cast<double>(slot.sourceZ.load(std::memory_order_relaxed))}};
                    slot.rtRedirected = false;
                    publishRtRedirect(i, slot.channel, false, {});
                }
                slot.targetGain.store(1.0f, std::memory_order_release);
                slot.targetCutoff.store(1.0f, std::memory_order_release);
                continue;
            }
            if (!slot.hasPosition.load(std::memory_order_acquire)) continue;
            const bool initialEval = slot.needsInitialEval.load(std::memory_order_acquire);
            const bool usefulOpening = slot.cornerValid;
            const std::uint8_t deferrals = slot.budgetDeferrals;
            slot.needsInitialEval.store(false, std::memory_order_release);
            work[workCount++] = PendingEval{
                i,
                slot.channel,
                {static_cast<double>(slot.sourceX.load(std::memory_order_relaxed)),
                 static_cast<double>(slot.sourceY.load(std::memory_order_relaxed)),
                 static_cast<double>(slot.sourceZ.load(std::memory_order_relaxed))},
                initialEval, usefulOpening, deferrals};
        }
    }

    if (!modes.anyEnabled() && !rayDirectionEnabled) {
        for (std::size_t i = 0; i < restoreCount; ++i) {
            const auto& base = restore[i];
            FmodSourceTap::applyRtAudioPosition(base.channel,
                static_cast<float>(base.source.x), static_cast<float>(base.source.y),
                static_cast<float>(base.source.z));
        }
        g_lastGain.store(1.0f, std::memory_order_relaxed);
        g_lastCutoff.store(1.0f, std::memory_order_relaxed);
        return;
    }
    if (!std::isfinite(listener.x) || !std::isfinite(listener.y) ||
        !std::isfinite(listener.z) ||
        std::abs(listener.x) > 3.0e7 || std::abs(listener.y) > 3.0e7 ||
        std::abs(listener.z) > 3.0e7) {
        return;
    }

    // Check listener immersion once per update rather than once per channel.
    const spr::BlockPos listenerBlock{
        static_cast<int>(std::floor(listener.x)),
        static_cast<int>(std::floor(listener.y)),
        static_cast<int>(std::floor(listener.z))};
    const bool listenerUnderwater = world.acousticsAt(listenerBlock).fluid;

    struct EvalOutput {
        std::size_t slotIndex{0};
        void* channel{nullptr};
        spr::Vec3 source{};
        spr::Vec3 effectiveSource{};
        float gain{1.0f};
        float cutoff{1.0f};
        bool redirected{false};
        bool cornerChecked{false};
        spr::CornerSoundPath corner{};
        spr::SourceReflectionPaths reflection{};
        bool reflectionChecked{false};
        // Set when SourceRayBudget denied this source: existing targets stay
        // untouched and the deferral counter promotes it next update.
        bool deferred{false};
    };
    std::array<EvalOutput, kMaxSources> outputs{};
    std::size_t outCount = 0;

    // One explicit unified ceiling for every source-related cast in this
    // update (direct occlusion, direction evaluation, corner paths and
    // source reflections). Room measurement casts keep their separate
    // RoomRayBudget ceiling. The wrapper hard-denies casts once a partition
    // is exhausted; a denied source is deferred whole rather than published
    // from an incomplete measurement.
    spr::SourceRayBudget budget;
    spr::SourceRayBudgetWorld budgetWorld(world, budget);

    // Audibility-prioritized order for spending the budget: sources without
    // targets first, then sources the budget previously deferred (bounded
    // fairness), then known useful openings, then nearest (loudest) first.
    std::array<spr::SourceScheduleItem, kMaxSources> schedule{};
    for (std::size_t i = 0; i < workCount; ++i) {
        const double dx = work[i].source.x - listener.x;
        const double dy = work[i].source.y - listener.y;
        const double dz = work[i].source.z - listener.z;
        schedule[i].index = i;
        schedule[i].needsInitialEval = work[i].needsInitialEval;
        schedule[i].usefulOpening = work[i].usefulOpening;
        schedule[i].deferrals = work[i].deferrals;
        schedule[i].distance = std::sqrt(dx * dx + dy * dy + dz * dz);
    }
    spr::prioritizeSources(schedule.data(), schedule.data() + workCount);

    auto deferSource = [&](std::size_t w) {
        EvalOutput out{};
        out.slotIndex = work[w].slotIndex;
        out.channel = work[w].channel;
        out.source = work[w].source;
        out.deferred = true;
        outputs[outCount++] = out;
    };

    // Rotate sampled axes as well as sources; a tight budget must not always
    // favour the same wall or permanently miss overhead reflections.
    static std::uint32_t reflectionDirectionStart = 0;
    static std::uint32_t cornerDirectionStart = 0;
    for (std::size_t n = 0; n < workCount; ++n) {
        const std::size_t w = schedule[n].index;
        spr::SoundInput input;
        input.listener = listener;
        input.source = work[w].source;
        input.listenerUnderwater = listenerUnderwater;
        input.sourceMaxDistance = static_cast<float>(config.maxSoundProcessingDistance);
        if (rayDirectionEnabled) {
            if (budget.primaryAllowance() == 0) { deferSource(w); continue; }
            spr::SoundPhysicsConfig directionConfig = config;
            directionConfig.materialWeightedDirections = true;
            // Per-source RT Audio runs at roughly 20 Hz. A modest ray budget keeps the
            // game thread bounded while still tracing real first/second-bounce paths.
            directionConfig.environmentEvaluationRayCount = std::min<std::uint32_t>(
                directionConfig.environmentEvaluationRayCount, 12u);
            directionConfig.environmentEvaluationRayBounces = std::min<std::uint32_t>(
                directionConfig.environmentEvaluationRayBounces, 2u);
            budgetWorld.beginPhase(spr::SourceRayBudgetWorld::Phase::Primary);
            const spr::AcousticResult res =
                spr::AcousticEvaluator::evaluate(budgetWorld, directionConfig, input);
            g_rtRaycasts.fetch_add(res.environmentRayCount, std::memory_order_relaxed);
            // A denied cast is not a miss: discard the whole measurement and
            // defer this source instead of publishing from partial data.
            if (budgetWorld.denied()) { deferSource(w); continue; }
            if (!res.evaluated) continue;
            if (res.redirected) {
                const spr::Vec3 offset = res.effectiveSource - work[w].source;
                g_rtReflectedEvaluations.fetch_add(1, std::memory_order_relaxed);
                g_rtLastOffsetMeters.store(
                    static_cast<float>(offset.length()), std::memory_order_relaxed);
                g_rtLastSourceX.store(static_cast<float>(work[w].source.x),
                                      std::memory_order_relaxed);
                g_rtLastSourceY.store(static_cast<float>(work[w].source.y),
                                      std::memory_order_relaxed);
                g_rtLastSourceZ.store(static_cast<float>(work[w].source.z),
                                      std::memory_order_relaxed);
                g_rtLastReflectedX.store(static_cast<float>(res.effectiveSource.x),
                                         std::memory_order_relaxed);
                g_rtLastReflectedY.store(static_cast<float>(res.effectiveSource.y),
                                         std::memory_order_relaxed);
                g_rtLastReflectedZ.store(static_cast<float>(res.effectiveSource.z),
                                         std::memory_order_relaxed);
            }
            float directGain = 1.0f;
            float directCutoff = 1.0f;
            double directOcclusion = 0.0;
            if (modes.anyEnabled()) {
                // Never evaluate with a partial ray set: crumbs produce racy
                // occlusion (a missed wall reads as clear) and, because a
                // partial draw is not a denial, the source would keep winning
                // those crumbs forever. Defer instead; bounded fairness
                // grants a full-strength pass on the next update cycle.
                if (budget.primaryAllowance() < config.maxOcclusionRays) {
                    deferSource(w);
                    continue;
                }
                spr::SoundPhysicsConfig directConfig = config;
                directConfig.maxOcclusionRays = std::max<std::uint32_t>(
                    1u, std::min(config.maxOcclusionRays, budget.primaryAllowance()));
                const spr::DirectOcclusionResult direct =
                    spr::AcousticEvaluator::evaluateDirectOcclusion(
                        budgetWorld, directConfig, input, modes);
                if (budgetWorld.denied()) { deferSource(w); continue; }
                if (direct.evaluated) {
                    directOcclusion = direct.occlusion;
                    directGain = std::clamp(direct.directGain, 0.0f, 1.0f);
                    directCutoff = modes.lowpassEnabled() || listenerUnderwater
                        ? std::clamp(direct.directCutoff, 0.010f, 1.0f) : 1.0f;
                }
            }
            spr::CornerSoundPath corner{};
            bool checked = false;
            // With occlusion enabled, only search when the source is blocked.
            // With it disabled, the path search performs its own centerline test;
            // it may steer the source, but must not change the direct gain/filter.
            if (!modes.anyEnabled() || directOcclusion > 1.0e-6) {
                // Corner and reflection searches draw from the shared 48-cast
                // auxiliary reserve (SourceRayBudget), not the user's per-source
                // direct-occlusion ray setting. Reserve six casts for reflection
                // candidates when enough budget remains. Room casts retain their
                // independent 400-cast ceiling.
                const std::uint32_t aux = budget.auxAllowance();
                const unsigned allowance = std::min(aux > 8 ? aux - 6 : aux, 32u);
                if (allowance >= 3) {
                    budgetWorld.beginPhase(spr::SourceRayBudgetWorld::Phase::Aux);
                    corner = spr::findCornerSoundPath(
                        budgetWorld, input.source, input.listener, allowance,
                        cornerDirectionStart++);
                    checked = true;
                    g_rtRaycasts.fetch_add(corner.casts, std::memory_order_relaxed);
                }
            }
            // M1/M2: spend only unused auxiliary allowance on per-source paths.
            // Measurements can only reduce the authorized wet send, never
            // increase it.
            spr::SourceReflectionPaths paths{};
            bool reflectionChecked = false;
            if (budget.auxAllowance() >= 2 && world.queriesAvailable()) {
                if (!checked)
                    budgetWorld.beginPhase(spr::SourceRayBudgetWorld::Phase::Aux);
                paths = spr::measureSourceReflections(
                    budgetWorld, input.source, input.listener,
                    std::min(budget.auxAllowance(), 6u),
                    reflectionDirectionStart++ % 6u);
                reflectionChecked = paths.casts > 0;
                g_rtRaycasts.fetch_add(paths.casts, std::memory_order_relaxed);
                if (paths.casts) {
                    g_rtSourceReflectionSamples.fetch_add(1, std::memory_order_relaxed);
                    g_rtEarlyReturns.fetch_add(paths.earlyCount, std::memory_order_relaxed);
                    g_rtLateReturns.fetch_add(paths.lateCount, std::memory_order_relaxed);
                }
            }
            // Any denied cast discards this source's whole result — including
            // valid direct-occlusion data from earlier phases — so a starved
            // source can never publish a half-measured path or gain.
            if (budgetWorld.denied()) { deferSource(w); continue; }
            if (corner.found) {
                // A found opening is quieter and duller than clear line-of-sight.
                if (modes.soundOcclusionEnabled() || modes.volumeEnabled())
                    directGain = std::max(directGain, corner.transmission);
                if (modes.lowpassEnabled()) {
                    directCutoff = std::max(directCutoff, 0.16f);
                    // Phase 2 aperture model: an opening right beside the
                    // direct line diffracts more treble than a gap sound
                    // must swing around to reach. Never below the historical
                    // 0.16 floor - this can only brighten toward physical
                    // openness, and corner paths only exist under RT Audio.
                    directCutoff = std::max(directCutoff, corner.apertureCutoff);
                }
            }
            // ISO 9613-1 air absorption (Phase 1 physics): air itself eats
            // treble with distance (~5 dB at 8 kHz over 48 m in reference
            // air), which is why a far-off voice is dull, not just quiet.
            // Folded into the same per-channel 2-pole lowpass the occlusion
            // path already owns - no extra DSP instances, no extra casts.
            // RT Audio only, and it follows the occlusion-lowpass toggle: a
            // user who turned muffled direct sound off keeps a flat path.
            if (modes.lowpassEnabled()) {
                directCutoff = std::min(directCutoff, spr::airAbsorptionCutoff(
                    static_cast<float>(schedule[n].distance)));
            }
            outputs[outCount++] = EvalOutput{
                work[w].slotIndex, work[w].channel, work[w].source,
                corner.found ? corner.bend : res.effectiveSource, directGain, directCutoff,
                corner.found || res.redirected, checked, corner, paths, reflectionChecked};
        } else {
            // Same no-partial-rays rule as the primary branch: defer crumbs
            // so bounded fairness can grant a full-strength pass next cycle.
            if (budget.primaryAllowance() < config.maxOcclusionRays) {
                deferSource(w);
                continue;
            }
            spr::SoundPhysicsConfig directConfig = config;
            directConfig.maxOcclusionRays = std::max<std::uint32_t>(
                1u, std::min(config.maxOcclusionRays, budget.primaryAllowance()));
            budgetWorld.beginPhase(spr::SourceRayBudgetWorld::Phase::Primary);
            const spr::DirectOcclusionResult res =
                spr::AcousticEvaluator::evaluateDirectOcclusion(
                    budgetWorld, directConfig, input, modes);
            if (budgetWorld.denied()) { deferSource(w); continue; }
            if (!res.evaluated) continue;
            outputs[outCount++] = EvalOutput{
                work[w].slotIndex, work[w].channel, work[w].source, work[w].source,
                std::clamp(res.directGain, 0.0f, 1.0f),
                modes.lowpassEnabled() || listenerUnderwater
                    ? std::clamp(res.directCutoff, 0.010f, 1.0f) : 1.0f,
                false};
        }
    }

    if (outCount == 0) return;
    std::array<EvalOutput, kMaxSources> applyPositions{};
    std::size_t applyCount = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (std::size_t k = 0; k < outCount; ++k) {
            Slot& slot = g_slots[outputs[k].slotIndex];
            // Verify the slot still owns the same channel before publishing targets.
            if (slot.channel != outputs[k].channel) continue;
            if (outputs[k].deferred) {
                // SourceRayBudget denied this source: keep existing targets
                // untouched and promote it in the next update's priority order
                // (bounded boost, so audibility reasserts afterwards).
                if (slot.budgetDeferrals < 8) ++slot.budgetDeferrals;
                if (slot.budgetDeferrals == 8) {
                    static double s_lastDeferLog = -1.0;
                    if (nowSec - s_lastDeferLog >= 5.0) {
                        SPZR_LOGW("occlusion: a source deferred 8x straight - "
                                  "budget is starving sources before they update");
                        s_lastDeferLog = nowSec;
                    }
                }
                // Stale-hold diagnostic: targets unchanged for >2 s while this
                // source keeps deferring. If the "muffle until I pass the
                // door" report is deferred-eval staleness, this is the line
                // that names it (slot + how long the old gain was held).
                // lastTargetChangeSec==0 means no change was ever published;
                // without the guard the age reads as "held for 258302.0s".
                if (slot.budgetDeferrals >= 3 && slot.lastTargetChangeSec > 0.0 &&
                    nowSec - slot.lastTargetChangeSec > 2.0) {
                    static double s_lastStaleLog = -1.0;
                    if (nowSec - s_lastStaleLog >= 5.0) {
                        SPZR_LOGW(
                            "occlusion stale: slot={} held gain={:.2f} "
                            "cutoff={:.2f} for {:.1f}s while deferred {}x straight",
                            k, slot.targetGain.load(std::memory_order_acquire),
                            slot.targetCutoff.load(std::memory_order_acquire),
                            nowSec - slot.lastTargetChangeSec,
                            slot.budgetDeferrals);
                        s_lastStaleLog = nowSec;
                    }
                }
                continue;
            }
            slot.budgetDeferrals = 0;
            // Publish only to the channel instance just checked above. Incomplete
            // budget results expire quickly; unavailable measurements do not add wet.
            if (rayDirectionEnabled && outputs[k].reflectionChecked) {
                slot.reflection = outputs[k].reflection;
                slot.reflectionSource = outputs[k].source;
                slot.reflectionListener = listener;
                slot.reflectionTime = nowSec;
                slot.reflectionValid = std::isfinite(nowSec);
                // M5: publish the freshness/movement guard with the measurement
                // so channelReflection() rejects it after movement, expiry or a
                // region/world change instead of re-reading stale paths.
                slot.reflectionGuard = spr::ReflectionMotionGuard{
                    outputs[k].source, listener, nowSec,
                    g_worldEpoch.load(std::memory_order_relaxed),
                    slot.reflectionValid};
            } else if (!rayDirectionEnabled || !world.queriesAvailable()) {
                slot.reflectionValid = false;
                slot.reflectionGuard = {};
            }
            const float priorGain =
                slot.targetGain.load(std::memory_order_acquire);
            const float priorCutoff =
                slot.targetCutoff.load(std::memory_order_acquire);
            slot.targetGain.store(outputs[k].gain, std::memory_order_release);
            slot.targetCutoff.store(outputs[k].cutoff, std::memory_order_release);
            // Target-change diagnostic (rate limited): proves whether fresh
            // evals republish after a door opens/breaks. Targets changing ->
            // measurements run and the verdict is geometry; targets never
            // changing -> the stale-hold line above owns the bug.
            if (std::abs(priorGain - outputs[k].gain) > 0.05f ||
                std::abs(priorCutoff - outputs[k].cutoff) > 0.05f) {
                slot.lastTargetChangeSec = nowSec;
                static double s_lastTargetLog = -1.0;
                if (nowSec - s_lastTargetLog >= 2.0) {
                    SPZR_LOGW("occlusion target: slot={} gain {:.2f}->{:.2f} "
                              "cutoff {:.2f}->{:.2f}",
                              k, priorGain, outputs[k].gain, priorCutoff,
                              outputs[k].cutoff);
                    s_lastTargetLog = nowSec;
                }
            }
            if (outputs[k].cornerChecked) {
                slot.cornerValid = outputs[k].corner.found;
                slot.cornerBend = outputs[k].corner.bend;
                slot.cornerTransmission = outputs[k].corner.transmission;
                slot.cornerSource = outputs[k].source;
                slot.cornerListener = listener;
                slot.cornerTime = nowSec;
            } else if (!rayDirectionEnabled) {
                slot.cornerValid = false;
            }
            if (rayDirectionEnabled) {
                if (outputs[k].corner.found || slot.cornerSmoothing) {
                    if (!outputs[k].redirected && slot.rtRedirected) {
                        // The fresh check did not re-establish any path (revoked
                        // by geometry or starved by the budget): snap straight
                        // back to the true source. Never glide the position
                        // through geometry that may have closed since the path
                        // was last verified.
                        outputs[k].effectiveSource = outputs[k].source;
                        outputs[k].redirected = false;
                        slot.cornerSmoothing = false;
                    } else {
                    // Smooth transitions toward and away from a bend. Never smooth
                    // across a teleport: the true path then has to be reacquired.
                    const spr::Vec3 desired = outputs[k].redirected
                        ? outputs[k].effectiveSource : outputs[k].source;
                    const spr::Vec3 previous = slot.rtRedirected
                        ? spr::Vec3{slot.rtX, slot.rtY, slot.rtZ} : outputs[k].source;
                    const spr::Vec3 delta = desired - previous;
                    const bool close = delta.lengthSquared() < 0.0025;
                    outputs[k].effectiveSource = close ? desired : previous + delta * 0.30;
                    if (!close) outputs[k].redirected = true;
                    slot.cornerSmoothing = outputs[k].corner.found || !close;
                    }
                }
                const bool moved = outputs[k].redirected &&
                    (!slot.rtRedirected ||
                     std::abs(static_cast<float>(outputs[k].effectiveSource.x) - slot.rtX) > 0.01f ||
                     std::abs(static_cast<float>(outputs[k].effectiveSource.y) - slot.rtY) > 0.01f ||
                     std::abs(static_cast<float>(outputs[k].effectiveSource.z) - slot.rtZ) > 0.01f);
                const bool restorePosition = !outputs[k].redirected && slot.rtRedirected;
                publishRtRedirect(outputs[k].slotIndex, slot.channel,
                                  outputs[k].redirected, outputs[k].effectiveSource);
                slot.rtRedirected = outputs[k].redirected;
                slot.rtX = outputs[k].redirected
                    ? static_cast<float>(outputs[k].effectiveSource.x) : 0.0f;
                slot.rtY = outputs[k].redirected
                    ? static_cast<float>(outputs[k].effectiveSource.y) : 0.0f;
                slot.rtZ = outputs[k].redirected
                    ? static_cast<float>(outputs[k].effectiveSource.z) : 0.0f;
                if (moved || restorePosition) {
                    EvalOutput position = outputs[k];
                    if (!position.redirected) position.effectiveSource = position.source;
                    applyPositions[applyCount++] = position;
                }
            } else if (slot.rtRedirected) {
                slot.cornerSmoothing = false;
                publishRtRedirect(outputs[k].slotIndex, slot.channel, false, {});
                slot.rtRedirected = false;
                slot.rtX = slot.rtY = slot.rtZ = 0.0f;
                EvalOutput position = outputs[k];
                position.effectiveSource = position.source;
                applyPositions[applyCount++] = position;
            }
            g_evaluated.fetch_add(1, std::memory_order_relaxed);
        }
    }
    for (std::size_t i = 0; i < applyCount; ++i) {
        const spr::Vec3 target = applyPositions[i].effectiveSource;
        if (FmodSourceTap::applyRtAudioPosition(
                applyPositions[i].channel, static_cast<float>(target.x),
                static_cast<float>(target.y), static_cast<float>(target.z))) {
            g_rtPositionWrites.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void FmodSourceOcclusion::updateDoppler(double nowSeconds, bool dopplerEnabled) noexcept {
    const spr::Vec3 listenerPos{
        static_cast<double>(g_listenerX.load(std::memory_order_relaxed)),
        static_cast<double>(g_listenerY.load(std::memory_order_relaxed)),
        static_cast<double>(g_listenerZ.load(std::memory_order_relaxed))};
    const spr::Vec3 listenerVel{
        static_cast<double>(g_listenerVx.load(std::memory_order_relaxed)),
        static_cast<double>(g_listenerVy.load(std::memory_order_relaxed)),
        static_cast<double>(g_listenerVz.load(std::memory_order_relaxed))};

    std::lock_guard<std::mutex> lock(g_mutex);
    reapFinishedLocked();

    if (!dopplerEnabled) {
        for (Slot& slot : g_slots) {
            if (slot.channel == nullptr) continue;
            restoreSlotPitchLocked(slot, /*channelStillValid=*/true);
        }
        g_lastDopplerPitch.store(1.0f, std::memory_order_relaxed);
        return;
    }

    constexpr float kPitchSmoothTauSec = 0.045f;
    for (Slot& slot : g_slots) {
        if (slot.channel == nullptr) continue;
        if (!slot.rtRedirected) refreshSlotFromFmod3DLocked(slot, nowSeconds);
        if (!slot.hasPosition.load(std::memory_order_acquire)) continue;

        const spr::Vec3 sourcePos{
            static_cast<double>(slot.sourceX.load(std::memory_order_relaxed)),
            static_cast<double>(slot.sourceY.load(std::memory_order_relaxed)),
            static_cast<double>(slot.sourceZ.load(std::memory_order_relaxed))};
        const spr::Vec3 sourceVel = currentSlotVelocityLocked(slot, nowSeconds);

        const float targetRatio =
            doppler::computePitchRatio(listenerPos, listenerVel, sourcePos, sourceVel);

        float smoothed = targetRatio;
        if (std::isfinite(nowSeconds) && nowSeconds > 0.0 && slot.lastDopplerTime > 0.0) {
            const double dt = nowSeconds - slot.lastDopplerTime;
            if (dt > 1.0e-4 && dt < 0.5) {
                const float alpha = std::clamp(
                    1.0f - std::exp(-static_cast<float>(dt) / kPitchSmoothTauSec),
                    0.05f, 1.0f);
                smoothed = slot.smoothedDoppler + (targetRatio - slot.smoothedDoppler) * alpha;
                if (std::abs(targetRatio - 1.0f) < 5.0e-4f &&
                    std::abs(smoothed - 1.0f) < 1.2e-3f) {
                    smoothed = 1.0f;
                }
            }
        }
        slot.smoothedDoppler = smoothed;
        if (std::isfinite(nowSeconds) && nowSeconds > 0.0) {
            slot.lastDopplerTime = nowSeconds;
        }
        applySlotDopplerLocked(slot, smoothed);
    }
}

#if defined(SPZR_HOST_TEST)
void FmodSourceOcclusion::setForceDspDopplerForTest(bool force) noexcept {
    g_forceDspDoppler.store(force, std::memory_order_relaxed);
}
#endif

FmodSourceOcclusionStatus FmodSourceOcclusion::status() noexcept {
    FmodSourceOcclusionStatus out;
    for (const Slot& slot : g_slots) {
        if (slot.active.load(std::memory_order_relaxed)) ++out.attachedSources;
    }
    out.processedBlocks = g_processed.load(std::memory_order_relaxed);
    out.evaluatedSources = g_evaluated.load(std::memory_order_relaxed);
    out.dopplerUpdates = g_dopplerUpdates.load(std::memory_order_relaxed);
    out.lastGain = g_lastGain.load(std::memory_order_relaxed);
    out.lastCutoff = g_lastCutoff.load(std::memory_order_relaxed);
    out.lastDopplerPitch = g_lastDopplerPitch.load(std::memory_order_relaxed);
    out.pitchControlAvailable = g_pitchAvailable.load(std::memory_order_relaxed);
    for (const Slot& slot : g_slots) {
        if (slot.active.load(std::memory_order_acquire) &&
            slot.hasPosition.load(std::memory_order_acquire))
            ++out.rtTrackedSources;
    }
    out.rtRedirectedSources = g_rtActiveRedirects.load(std::memory_order_relaxed);
    out.rtRaycasts = g_rtRaycasts.load(std::memory_order_relaxed);
    out.rtSourceReflectionSamples = g_rtSourceReflectionSamples.load(std::memory_order_relaxed);
    out.rtEarlyReturns = g_rtEarlyReturns.load(std::memory_order_relaxed);
    out.rtLateReturns = g_rtLateReturns.load(std::memory_order_relaxed);
    out.rtReflectedEvaluations =
        g_rtReflectedEvaluations.load(std::memory_order_relaxed);
    out.rtPositionWrites = g_rtPositionWrites.load(std::memory_order_relaxed);
    out.rtSet3DRedirects = g_rtSet3DRedirects.load(std::memory_order_relaxed);
    out.rtLastOffsetMeters = g_rtLastOffsetMeters.load(std::memory_order_relaxed);
    out.rtLastSourceX = g_rtLastSourceX.load(std::memory_order_relaxed);
    out.rtLastSourceY = g_rtLastSourceY.load(std::memory_order_relaxed);
    out.rtLastSourceZ = g_rtLastSourceZ.load(std::memory_order_relaxed);
    out.rtLastReflectedX = g_rtLastReflectedX.load(std::memory_order_relaxed);
    out.rtLastReflectedY = g_rtLastReflectedY.load(std::memory_order_relaxed);
    out.rtLastReflectedZ = g_rtLastReflectedZ.load(std::memory_order_relaxed);
    return out;
}

} // namespace sprbedrock::audio
