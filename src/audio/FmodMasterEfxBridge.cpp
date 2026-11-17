#include "audio/FmodMasterEfxBridge.hpp"

#include "audio/FmodSourceTap.hpp"
#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <limits>
#include <thread>
#include <vector>

#include "audio/FmodDspAbi.hpp"
#include "audio/OpenAlSoftEfx.hpp"
#include "audio/PushSourceRenderer.hpp"
#include "sprz/SendSmoothing.hpp"
#include "sprz/AcousticPermission.hpp"
#include "spr/SoundPhysicsConfig.hpp"
#include "sprz/Log.hpp"

namespace sprbedrock::audio {
namespace {

using fmodabi::DspDescription;
using fmodabi::DspState;
using Result = fmodabi::Result;

constexpr std::uint32_t kPluginSdkVersion = 110;
constexpr int kChannels = 2;
constexpr int kMaxBlockFrames = 1024;
constexpr int kQueueSlots = 4;
// Only used until the first room measurement arrives. After that the echo send is
// whatever the evaluator measured: a fixed send here made the echo audible in open
// fields, which is the one thing a cave signature must not do.
// The startup echo send must be ZERO. It used to be 0.25, and that value is the whole
// "echo has a life of its own and my toggle does nothing" bug:
//
//   * the Echo toggle is only consulted INSIDE the measurement branch, so with no
//     measurement it is never read;
//   * the send was already live at 0.25 from wiring, applied to the summed master mix;
//   * therefore echo ran at a fixed 25% on every sound in the game - menus included -
//     and switching the Echo card off changed nothing, because nothing read the card.
//
// Unmeasured sends start silent; a measured zero stays zero so open terrain can stop
// injecting new reverb/echo while the already-running effect return is rendered out.
constexpr float kEchoSendGain = 0.0f;
// One block of latency is inherent: the FMOD callback can only return audio that
// has already been rendered. A small ring keeps the mixer from serializing with
// the worker; a full ring means dry pass-through, never a stall.

struct Block {
    std::array<float, kMaxBlockFrames * kChannels> samples{};
    int frames{0};
    std::uint64_t sequence{0};
};

// Single-producer (mixer) / single-consumer (worker) ring. The producer never
// blocks: a full ring is counted as an overrun and the block passes through dry.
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
BlockRing g_inRing;   // mixer -> worker (dry input)
BlockRing g_outRing;  // worker -> mixer (processed output)
std::atomic<bool> g_reverb{true};
std::atomic<bool> g_echo{true};
std::atomic<float> g_wet{0.0f};
std::mutex g_acousticsMutex;
spr::AcousticResult g_acoustics{};
bool g_haveAcoustics = false;
std::chrono::steady_clock::time_point g_acousticsTime{};
std::atomic<std::uint64_t> g_acousticUpdates{0};
// Blocks rendered while no measurement existed. Non-zero and equal to processedBlocks
// is the signature of "the effects ran on defaults", which is what 0.1.5.4 shipped.
std::atomic<std::uint64_t> g_failClosedBlocks{0};
// Room shape from the environment measurement. Zero decay means "no measurement", and
// the render path treats that exactly like missing acoustics: silent sends.
std::atomic<float> g_roomDecay{0.0f};
std::atomic<float> g_roomDensity{0.0f};
std::atomic<float> g_roomGainHF{1.0f};
std::atomic<bool> g_roomShapePending{false};
std::atomic<std::uint64_t> g_roomShapes{0};
// Menu gate. The master-bus DSP processes the SUMMED mix, so it cannot tell a menu
// click from a mob: by the time audio reaches it, they are the same buffer. This is the
// only information available at that point in the graph - whether a UI sound was
// recently played - so the gate uses exactly that.
//
// Behaviour: while a UI sound is active, and for a short tail afterwards, every
// auxiliary send is muted. The dry signal is untouched, so the menu still sounds
// completely normal, it simply does not get the room applied to it.
// 500 ms. A menu click is followed by a hover, a selection, a page transition; the
// gate has to outlast the whole interaction or the room creeps back in between
// individual UI sounds. Dry audio costs nothing, so erring long is free.
std::atomic<std::uint64_t> g_uiGateWindowNs{500'000'000ULL};  // 500 ms
std::atomic<bool> g_uiGateActive{false};
std::atomic<std::uint64_t> g_uiGateBlocks{0};
std::atomic<std::uint64_t> g_uiCallbackBypassBlocks{0};
std::atomic<std::uint64_t> g_uiGateEvaluations{0};
std::atomic<std::uint64_t> g_uiGateLastDeltaNs{0};
std::atomic<float> g_lastReverbSend{-1.0f};
std::atomic<float> g_lastEchoSend{-1.0f};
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

void* g_system = nullptr;
void* g_group = nullptr;
void* g_dsp = nullptr;
CreateDspFn g_createDsp = nullptr;
AddDspFn g_addDsp = nullptr;
RemoveDspFn g_removeDsp = nullptr;
ReleaseDspFn g_releaseDsp = nullptr;
LockDspFn g_lockDsp = nullptr;
UnlockDspFn g_unlockDsp = nullptr;

void workerLoop() noexcept {
    // All OpenAL/ALC calls in this file happen on this thread; the mixer thread
    // never touches the context.
    OpenAlSoftEfx efx;
    const int rate = g_sampleRate.load(std::memory_order_acquire);
    if (!efx.initializeLoopback(rate)) {
        SPRZ_LOGW("EFX bridge: loopback init failed at {} Hz; master DSP stays dry", static_cast<int>(rate));
        g_workerReady.store(false, std::memory_order_release);
        g_dryOnly.store(true, std::memory_order_release);
        g_workerRun.store(false, std::memory_order_release);
        return;
    }
    g_auxSends.store(efx.maxAuxiliarySends(), std::memory_order_release);

    ALCcontext* previous = efx.makeCurrent();
    if (alcGetCurrentContext() != efx.context()) {
        SPRZ_LOGW("EFX bridge: the loopback context is not current on the worker thread; "
                  "reverb would render silently, staying dry");
        efx.restoreCurrent(previous);
        efx.shutdown();
        g_workerReady.store(false, std::memory_order_release);
        g_dryOnly.store(true, std::memory_order_release);
        g_workerRun.store(false, std::memory_order_release);
        return;
    }
    spr::SoundPhysicsConfig config;
    const bool bandsOk = efx.configureReverbBands(config);
    // Per-source rendering is additive: it runs alongside the master-bus path and
    // contributes wet only, so enabling it can never remove the effects that already
    // work. If it fails to start, the master path carries on unchanged.
    const bool perSource = PushSourceRenderer::start(efx.outputRate());
    SPRZ_LOGI("per-source renderer: {} (cap={} sources)", perSource ? "enabled" : "disabled",
              static_cast<int>(PushSourceRenderer::kMaxSources));
    if (!bandsOk)
        SPRZ_LOGW("EFX bridge: reverb bands rejected (type invalid or context not current); "
                  "the tail will be whatever the default effect provides");

    // A loopback device only renders what it has sources for, so the dry mix is
    // fed through one looping source and the wet tail is read back out.
    ALuint buffer = 0, source = 0;
    alGenBuffers(1, &buffer);
    alGenSources(1, &source);
    if (buffer == 0 || source == 0) {
        SPRZ_LOGW("EFX bridge: loopback source allocation failed; staying dry");
        if (buffer != 0) alDeleteBuffers(1, &buffer);
        if (source != 0) alDeleteSources(1, &source);
        efx.restoreCurrent(previous);
        efx.shutdown();
        g_workerReady.store(false, std::memory_order_release);
        g_dryOnly.store(true, std::memory_order_release);
        g_workerRun.store(false, std::memory_order_release);
        return;
    }
    std::vector<ALuint> queued;
    // No silent primer. A one-second primer used to be queued here, which put every
    // real block 94 blocks (about 0.9 s of audio) BEHIND it - the render never reached
    // the audio that mattered and the wet path measured exactly zero. The source is a
    // plain streaming source now: the first real block starts it, and the restart
    // below covers the underruns between FMOD blocks.
    std::vector<short> silence(static_cast<std::size_t>(kMaxBlockFrames) * kChannels, 0);
    alBufferData(buffer, AL_FORMAT_STEREO16, silence.data(),
                 static_cast<ALsizei>(silence.size() * sizeof(short)), efx.outputRate());
    // This source is a STREAMING source, so it must never be given a static
    // AL_BUFFER. OpenAL rejects queueing onto a source that has one
    // (AL_INVALID_OPERATION = 0xA004), and every alSourceQueueBuffers below then fails
    // silently: the source plays its static buffer and nothing else. That is exactly
    // what shipped - the loopback rendered its silent buffer forever, so the wet path
    // had no signal to send and no reverb was ever audible, while every status field
    // claimed the wiring was fine. The silence is queued instead of assigned, and the
    // queue call is now error-checked rather than assumed.
    alSourcei(source, AL_LOOPING, AL_FALSE);
    alDeleteBuffers(1, &buffer);
    buffer = 0;
    if (const ALenum queueError = alGetError(); queueError != AL_NO_ERROR)
        SPRZ_LOGW("EFX bridge: queueing the loopback silence failed (0x{:x}); the wet path "
                  "cannot receive audio", static_cast<unsigned>(queueError));

    auto renderSamples = reinterpret_cast<void (*)(ALCdevice*, ALCvoid*, ALCsizei)>(
        alcGetProcAddress(efx.device(), "alcRenderSamplesSOFT"));
    if (renderSamples == nullptr) {
        SPRZ_LOGW("EFX bridge: alcRenderSamplesSOFT unavailable; staying dry");
        alSourceStop(source);
        alDeleteSources(1, &source);
        alDeleteBuffers(1, &buffer);
        efx.restoreCurrent(previous);
        efx.shutdown();
        g_workerReady.store(false, std::memory_order_release);
        g_dryOnly.store(true, std::memory_order_release);
        g_workerRun.store(false, std::memory_order_release);
        return;
    }

    // Connect the loopback source to the effect slots. Skipping this leaves every
    // slot without a send, and OpenAL computes no wet path for a slot a source is not
    // connected to: the effects exist, the render runs, and the output is the dry
    // signal plus the render history - heard as a slap with no room.
    // Ask the toggles at wiring time as well. Wiring happens on the worker thread
    // shortly after tick() has stored the current feature state, so this reflects the
    // user's actual menu settings rather than a compile-time default.
    const bool reverbEnabled = g_reverb.load(std::memory_order_relaxed);
    const bool echoEnabled = g_echo.load(std::memory_order_relaxed);
    const bool wired = efx.wireLoopbackSource(source, 0.0f,
                                              echoEnabled ? kEchoSendGain : 0.0f);
    (void)reverbEnabled;
    const auto wiring = efx.inspectWiring(source);
    g_wiredSends.store(wiring.auxiliarySends, std::memory_order_relaxed);
    g_wiredEcho.store(wiring.echoSendIndex >= 0, std::memory_order_relaxed);
    g_wiredReverb.store(wiring.reverbSendIndex >= 0, std::memory_order_relaxed);

    g_workerReady.store(true, std::memory_order_release);
    g_dryOnly.store(false, std::memory_order_release);
    SPRZ_LOGI("OpenAL Soft EFX master DSP attached (rate={} Hz, auxSends={}, loopback={})",
              efx.outputRate(), efx.maxAuxiliarySends(), efx.isLoopback());
    SPRZ_LOGI("EFX send wiring: wired={} reverbSend={} echoSend={} error=0x{:x}", wired,
              wiring.reverbSendIndex, wiring.echoSendIndex,
              static_cast<unsigned>(wiring.lastError));
    if (!wired || wiring.reverbSendIndex < 0)
        SPRZ_LOGW("EFX bridge: the loopback source is not connected to the reverb slot; "
                  "reverb cannot be audible in this configuration");

    std::vector<float> rendered(static_cast<std::size_t>(kMaxBlockFrames) * kChannels);
    std::vector<short> pcm(static_cast<std::size_t>(kMaxBlockFrames) * kChannels);
    std::array<float, 4> smoothedReverbSend{};
    float smoothedEchoSend = 0.0f;
    sprz::audio::AcousticPermission permission;
    efx.applySilentSends(source);

    while (g_workerRun.load(std::memory_order_acquire)) {
        // The mixer publishes the input ring itself (see readCallback). The worker only
        // consumes. Publishing here instead was a genuine single-producer violation and
        // it had two visible symptoms: the worker could publish a half-written slot the
        // mixer was still filling, and when the ring filled up, publish() silently
        // dropped the heading block while the read index kept advancing - so the dry
        // audio skipped and stale slots were handed out.
        Block* in = g_inRing.consumerSlot();
        if (in == nullptr) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        const int frames = std::min(in->frames, kMaxBlockFrames);
        spr::AcousticResult acoustics;
        bool have = false;
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(g_acousticsMutex);
            acoustics = g_acoustics;
            have = g_haveAcoustics && acoustics.evaluated &&
                now >= g_acousticsTime && now - g_acousticsTime < std::chrono::seconds(2);
        }
        bool finite = std::isfinite(acoustics.echoSendGain);
        float reverbEnergy = 0;
        for (float gain : acoustics.sendGain) {
            finite = finite && std::isfinite(gain);
            reverbEnergy = std::max(reverbEnergy, gain);
        }
        have = have && finite;
        const bool allowed = have &&
            ((g_reverb.load(std::memory_order_relaxed) && reverbEnergy > 1e-5f) ||
             (g_echo.load(std::memory_order_relaxed) && acoustics.echoSendGain > 1e-5f));
        const float dt = rate > 0 ? static_cast<float>(frames) / rate : .01f;
        const double seconds = std::chrono::duration<double>(now.time_since_epoch()).count();
        const float outputPermission = permission.step(allowed, seconds, dt);
        const float baseWet = std::clamp(g_wet.load(std::memory_order_relaxed), 0.0f, .8f);
        const float wet = baseWet * outputPermission;
        // The per-source renderer must keep running even when the master bus is
        // bypassed: with reverb toggled off g_wet is 0, and gating per-source work on
        // it starved every channel and filled the batch ring until it dropped blocks.
        const bool anyWetPath = true; // Drain queues/render tails even when the return is muted.
        if (frames > 0 && anyWetPath) {
            for (int i = 0; i < frames * kChannels; ++i) {
                const float v = std::clamp(in->samples[static_cast<std::size_t>(i)], -1.0f, 1.0f);
                pcm[static_cast<std::size_t>(i)] = static_cast<short>(v * 32767.0f);
            }
            ALuint queueBuffer = 0;
            alGenBuffers(1, &queueBuffer);
            alBufferData(queueBuffer, AL_FORMAT_STEREO16, pcm.data(),
                         static_cast<ALsizei>(static_cast<std::size_t>(frames) * kChannels * sizeof(short)),
                         efx.outputRate());
            alSourceQueueBuffers(source, 1, &queueBuffer);
            if (const ALenum queueError = alGetError(); queueError != AL_NO_ERROR) {
                static bool warnedQueue = false;
                if (!warnedQueue) {
                    warnedQueue = true;
                    SPRZ_LOGW("EFX bridge: per-block queue onto the loopback failed (0x{:x}); "
                              "the wet path receives no audio", static_cast<unsigned>(queueError));
                }
                alDeleteBuffers(1, &queueBuffer);
            } else {
                queued.push_back(queueBuffer);
            }
            // A streaming source that runs out of buffers STOPS. FMOD delivers blocks as
            // the game runs, so the loopback routinely underruns between blocks; without
            // this the source stays stopped after the first gap and the wet path is dead
            // from then on. Restarting is cheap and idempotent.
            ALint state = 0;
            alGetSourcei(source, AL_SOURCE_STATE, &state);
            if (state != AL_PLAYING) alSourcePlay(source);
            ALint done = 0;
            alGetSourcei(source, AL_BUFFERS_PROCESSED, &done);
            while (done-- > 0 && !queued.empty()) {
                ALuint finished = 0;
                alSourceUnqueueBuffers(source, 1, &finished);
                alDeleteBuffers(1, &finished);
                queued.erase(queued.begin());
            }

            // MENU GATE. The master bus cannot distinguish sounds - a menu click and a
            // mob are the same buffer by the time this runs - so the only available
            // signal is "a UI sound was played recently". While that holds, mute every
            // auxiliary send and pass the original FMOD block straight through, so the
            // menu remains audible but dry. This master-bus gate cannot distinguish UI
            // from world audio in the same block; per-source routing is the eventual
            // precise solution.
            //
            // This runs before everything else so a UI block never gets a room or an
            // echo, regardless of what the acoustics say.
            {
                const std::uint64_t window = g_uiGateWindowNs.load(std::memory_order_relaxed);
                const std::uint64_t lastUi = FmodSourceTap::lastUiSoundNs();
                const std::uint64_t nowNs = FmodSourceTap::nowMonotonicNs();
                g_uiGateLastDeltaNs.store(lastUi != 0 && nowNs >= lastUi ? nowNs - lastUi : 0,
                                          std::memory_order_relaxed);
                g_uiGateEvaluations.fetch_add(1, std::memory_order_relaxed);
                const bool uiRecent = lastUi != 0 && nowNs >= lastUi && (nowNs - lastUi) <= window;
                g_uiGateActive.store(uiRecent, std::memory_order_relaxed);
                if (uiRecent) {
                    efx.applySilentSends(source);
                    g_uiGateBlocks.fetch_add(1, std::memory_order_relaxed);
                    g_lastReverbSend.store(0.0f, std::memory_order_relaxed);
                    g_lastEchoSend.store(0.0f, std::memory_order_relaxed);
                    // Keep the loopback queue moving so UI audio cannot leave old wet
                    // blocks queued, but do not publish that render. The master DSP is
                    // a summed bus: the UI sample and world sample are indistinguishable
                    // here. Publish the original block verbatim instead. Previously this
                    // path continued without publishing, allowing a stale/empty block
                    // from g_outRing to replace the live FMOD input and mute menu clicks.
                    std::fill(rendered.begin(), rendered.end(), 0.0f);
                    renderSamples(efx.device(), rendered.data(), frames);
                    Block* out = g_outRing.producerSlot();
                    if (out != nullptr) {
                    out->frames = frames;
                    out->sequence = in->sequence;
                    std::copy_n(in->samples.begin(),
                                static_cast<std::size_t>(frames) * kChannels,
                                out->samples.begin());
                    g_outRing.publish();
                    }
                    g_processed.fetch_add(1, std::memory_order_relaxed);
                    g_inRing.release();
                    continue;
                }
            }

            // Shape the room itself. A room is not a per-block property, so it is
            // written only when it changes; the effect parameters then persist while
            // the per-block sends modulate how loud that room is right now.
            if (g_roomShapePending.exchange(false, std::memory_order_acq_rel)) {
                const float decay = g_roomDecay.load(std::memory_order_relaxed);
                const float density = g_roomDensity.load(std::memory_order_relaxed);
                const float hf = g_roomGainHF.load(std::memory_order_relaxed);
                if (decay > 0.0f) efx.applyReverbShape(decay, density, hf);
            }

            // Apply the room measured on the game thread. The context is bound on
            // this thread, which is the one thing everything below depends on: a
            // context that is not current makes every call fail silently and the
            // render comes out dry while reporting no error to the caller.
            {
                if (allowed) {
                    // Smooth send-level changes on the audio worker. Falling sends use
                    // a longer time constant so cave exits do not click; only the input
                    // to each effect is ramped. EFX effect gain/decay stay intact, so
                    // already-generated reverb continues through its natural tail.
                    const float dt = rate > 0 ? static_cast<float>(frames) / rate : 0.01f;
                    for (std::size_t i = 0; i < acoustics.sendGain.size(); ++i) {
                        const float target = g_reverb.load(std::memory_order_relaxed)
                            ? std::clamp(acoustics.sendGain[i] * baseWet, 0.0f, 1.0f) : 0.0f;
                        smoothedReverbSend[i] = sprz::audio::smoothSend(
                            smoothedReverbSend[i], target, dt);
                        acoustics.sendGain[i] = smoothedReverbSend[i];
                    }
                    const bool echoOn = g_echo.load(std::memory_order_relaxed);
                    const float echoTarget = echoOn
                        ? std::clamp(acoustics.echoSendGain, 0.0f, 1.0f) : 0.0f;
                    smoothedEchoSend = sprz::audio::smoothSend(
                        smoothedEchoSend, echoTarget, dt);
                    acoustics.echoSendGain = smoothedEchoSend;
                    efx.applyLoopbackAcoustics(source, acoustics, 1.0f);
                    const float send = *std::max_element(acoustics.sendGain.begin(),
                                                         acoustics.sendGain.end());
                    g_lastReverbSend.store(send, std::memory_order_relaxed);
                    g_lastEchoSend.store(smoothedEchoSend, std::memory_order_relaxed);
                } else {
                    // FAIL CLOSED. This branch did not exist, and its absence is what
                    // the device heard: with no measurement ever published
                    // (acousticUpdates=0 for a whole session), the sends were never
                    // written at all, so they stayed at OpenAL's defaults - non-zero.
                    // Reverb and echo then ran at full strength on the summed master
                    // mix, in every location, on every sound including menu clicks.
                    // "Effects work on their own and cannot be controlled" was literally
                    // true: nothing was controlling them.
                    //
                    // Silence both sends until a real measurement exists. The direct
                    // path is untouched, so this costs dry audio nothing.
                    efx.applySilentSends(source);
                    smoothedReverbSend.fill(0.0f);
                    smoothedEchoSend = 0.0f;
                    g_lastReverbSend.store(0.0f, std::memory_order_relaxed);
                    g_lastEchoSend.store(0.0f, std::memory_order_relaxed);
                    g_failClosedBlocks.fetch_add(1, std::memory_order_relaxed);
                }
            }

            std::fill(rendered.begin(), rendered.end(), 0.0f);
            renderSamples(efx.device(), rendered.data(), frames);
            // Each tracked channel renders into its own source and the wet return is
            // summed onto the master render. Both paths share one loopback device, so
            // this costs one extra mix per block rather than a second engine.
            if (PushSourceRenderer::running())
                PushSourceRenderer::pump(rendered.data(), frames);

            Block* out = g_outRing.producerSlot();
            if (out != nullptr) {
                out->frames = frames;
                out->sequence = in->sequence;
                for (int i = 0; i < frames * kChannels; ++i) {
                    const float dry = in->samples[static_cast<std::size_t>(i)];
                    // Blend the rendered bus against the original instead of adding
                    // its direct component a second time. With no wet EFX, rendered
                    // equals dry and the output remains bit-level steady in gain.
                    const float processed = rendered[static_cast<std::size_t>(i)];
                    out->samples[static_cast<std::size_t>(i)] =
                        dry + (processed - dry) * wet;
                }
                g_outRing.publish();
            }
        }
        g_inRing.release();
        g_processed.fetch_add(1, std::memory_order_relaxed);
    }

    if (PushSourceRenderer::running()) PushSourceRenderer::stop();
    alSourceStop(source);
    for (ALuint queuedBuffer : queued) alDeleteBuffers(1, &queuedBuffer);
    queued.clear();
    alDeleteSources(1, &source);
    alDeleteBuffers(1, &buffer);
    efx.restoreCurrent(previous);
    efx.shutdown();
    g_workerReady.store(false, std::memory_order_release);
}

// FMOD mixer thread. No locks, no allocation, no ALC.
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

    // Unsupported layouts and blocks outside the bounded worker capacity stay as
    // complete dry pass-through. Never clamp frames and leave the tail uninitialized.
    if (channels != kChannels || frames == 0 || frames > kMaxBlockFrames ||
        g_dryOnly.load(std::memory_order_acquire)) return 0;

    // UI audio must never be replaced by the asynchronous master-bus result. The
    // callback has already copied the current FMOD block to `out`; during a recent
    // UI-sound window, drain queued output and return that block unchanged. The worker
    // still has its own send gate, while this callback-side bypass prevents stale
    // audio from replacing menu clicks.
    const std::uint64_t lastUi = FmodSourceTap::lastUiSoundNs();
    const std::uint64_t nowNs = FmodSourceTap::nowMonotonicNs();
    const std::uint64_t uiWindow = g_uiGateWindowNs.load(std::memory_order_relaxed);
    if (lastUi != 0 && nowNs >= lastUi && nowNs - lastUi <= uiWindow) {
        Block* stale = g_outRing.consumerSlot();
        while (stale != nullptr) {
            g_outRing.release();
            stale = g_outRing.consumerSlot();
        }
        g_uiCallbackBypassBlocks.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    const int frameCount = static_cast<int>(frames);
    const std::uint64_t callbackSequence =
        g_callbackSequence.fetch_add(1, std::memory_order_relaxed) + 1;
    Block* slot = g_inRing.producerSlot();
    if (slot == nullptr) {
        g_dryBlocks.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    slot->frames = frameCount;
    slot->sequence = callbackSequence;
    for (int i = 0; i < frameCount * kChannels; ++i)
        slot->samples[static_cast<std::size_t>(i)] = in[static_cast<std::size_t>(i)];
    g_inRing.publish();

    // Drain all ready outputs and use the newest eligible block within one ring
    // depth. Stale/future/mismatched blocks are released, never allowed to wedge the
    // consumer or replace this callback with invalid audio.
    bool matched = false;
    Block* done = g_outRing.consumerSlot();
    while (done != nullptr) {
        const bool notFuture = done->sequence <= callbackSequence;
        const bool bounded = notFuture &&
            callbackSequence - done->sequence < static_cast<std::uint64_t>(kQueueSlots);
        if (bounded && done->frames == frameCount) {
            std::copy_n(done->samples.begin(), static_cast<std::size_t>(frameCount) * kChannels, out);
            matched = true;
        }
        g_outRing.release();
        done = g_outRing.consumerSlot();
    }
    if (!matched) g_dryBlocks.fetch_add(1, std::memory_order_relaxed);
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
    std::strncpy(description.name, "SPRZ Master EFX", 31);
    description.version = 1;
    description.numInputBuffers = 1;
    description.numOutputBuffers = 1;
    description.create = &createCallback;
    description.read = &readCallback;
    return description;
}

bool attachDsp(void* system, void* group) noexcept {
    // FMOD may retain this pointer for the DSP lifetime. It must never be stack-local.
    static const DspDescription description = makeMasterDescription();
    if (g_lockDsp != nullptr) g_lockDsp(system);
    void* dsp = nullptr;
    const Result created = g_createDsp(system, &description, &dsp);
    Result added = -1;
    if (created == 0 && dsp != nullptr) added = g_addDsp(group, -1, dsp);
    if (g_unlockDsp != nullptr) g_unlockDsp(system);

    if (created != 0 || added != 0 || dsp == nullptr) {
        if (dsp != nullptr && g_releaseDsp != nullptr) g_releaseDsp(dsp);
        SPRZ_LOGW("EFX bridge: master DSP attach failed (create={}, add={})",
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
    if (g_dsp != nullptr) return; // already attached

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

    // Start the worker first and wait briefly for its loopback device: the DSP must
    // not be attached before there is something to process audio with.
    if (!g_workerRun.load(std::memory_order_acquire)) {
        if (g_worker.joinable()) g_worker.join();
        g_workerRun.store(true, std::memory_order_release);
        g_sampleRate.store(rate, std::memory_order_release);
        g_inRing.reset();
        g_outRing.reset();
        g_dryOnly.store(true, std::memory_order_release);
        g_worker = std::thread(workerLoop);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (!g_workerReady.load(std::memory_order_acquire) &&
           g_workerRun.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!g_workerReady.load(std::memory_order_acquire)) return;

    if (attachDsp(fmodSystem, group))
        SPRZ_LOGI("FMOD master DSP attached to master channel group (rate={} Hz)",
              static_cast<int>(rate));
}

void FmodMasterEfxBridge::publishAcoustics(const spr::AcousticResult& acoustics) noexcept {
    std::lock_guard<std::mutex> lock(g_acousticsMutex);
    g_acoustics = acoustics;
    g_haveAcoustics = true;
    g_acousticsTime = std::chrono::steady_clock::now();
    g_acousticUpdates.fetch_add(1, std::memory_order_relaxed);
}

void FmodMasterEfxBridge::setUiGateWindowMs(std::uint32_t milliseconds) noexcept {
    g_uiGateWindowNs.store(static_cast<std::uint64_t>(milliseconds) * 1'000'000ULL,
                           std::memory_order_relaxed);
}

void FmodMasterEfxBridge::publishRoomShape(float decaySeconds, float density,
                                           float gainHF) noexcept {
    g_roomDecay.store(std::isfinite(decaySeconds) ? decaySeconds : 0.0f,
                      std::memory_order_relaxed);
    g_roomDensity.store(std::isfinite(density) ? density : 0.0f, std::memory_order_relaxed);
    g_roomGainHF.store(std::isfinite(gainHF) ? gainHF : 1.0f, std::memory_order_relaxed);
    g_roomShapePending.store(true, std::memory_order_release);
    g_roomShapes.fetch_add(1, std::memory_order_relaxed);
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
    {
        std::lock_guard<std::mutex> acousticsLock(g_acousticsMutex);
        g_acoustics = spr::AcousticResult{};
        g_haveAcoustics = false;
    }
}

bool FmodMasterEfxBridge::attached() noexcept {
    return g_dsp != nullptr;
}

FmodMasterEfxStatus FmodMasterEfxBridge::status() noexcept {
    FmodMasterEfxStatus out;
    out.workerReady = g_workerReady.load(std::memory_order_acquire);
    out.dspAttached = g_dsp != nullptr;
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
        out.perSourceDropped = perSource.blocksDropped;
    }
    out.echoWired = g_wiredEcho.load(std::memory_order_relaxed);
    out.reverbWired = g_wiredReverb.load(std::memory_order_relaxed);
    return out;
}

} // namespace sprbedrock::audio
