// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "audio/FmodSourceTap.hpp"
#include "audio/FmodChannelTap.hpp"
#include "audio/FmodLookup.hpp"
#include "audio/FmodSourceOcclusion.hpp"
#include "audio/OpenAlEchoEligibility.hpp"

#include "bedrock/InlineHook.hpp"
#include "spzr/Log.hpp"

#include <dlfcn.h>
#include <link.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string_view>
#include <time.h>
#include <unistd.h>

namespace sprbedrock::audio {
namespace {
using Result = int;
struct FmodVector { float x, y, z; };
using PlaySoundFn = Result (*)(void*, void*, void*, bool, void**);
using GetChannelModeFn = Result (*)(void*, unsigned int*);
using GetSoundNameFn = Result (*)(void*, char*, int);
using Set3DAttributesFn = Result (*)(void*, const FmodVector*, const FmodVector*);
using Set3DListenerFn = Result (*)(void*, int, const FmodVector*, const FmodVector*,
                                   const FmodVector*, const FmodVector*);
using Get3DMinMaxDistanceFn = Result (*)(void*, float*, float*);

constexpr char kPlaySoundName[] =
    "_ZN4FMOD6System9playSoundEPNS_5SoundEPNS_12ChannelGroupEbPPNS_7ChannelE";
constexpr char kGetChannelModeName[] = "_ZN4FMOD14ChannelControl7getModeEPj";
constexpr char kGetSoundNameName[] = "_ZN4FMOD5Sound7getNameEPci";
constexpr char kSetSource3DName[] =
    "_ZN4FMOD14ChannelControl15set3DAttributesEPK11FMOD_VECTORS3_";
constexpr char kSetListener3DName[] =
    "_ZN4FMOD6System23set3DListenerAttributesEiPK11FMOD_VECTORS3_S3_S3_";
constexpr char kGet3DMinMaxDistanceName[] =
    "_ZN4FMOD14ChannelControl19get3DMinMaxDistanceEPfS1_";

std::mutex g_installMutex;
// Held while our detours live inside libfmod.so so the mapping cannot be unmapped
// underneath them. Released in uninstall().
void* g_library = nullptr;
void* g_playTarget = nullptr;
void* g_sourceTarget = nullptr;
void* g_listenerTarget = nullptr;
// Static-lifetime raw pointers published BEFORE each detour goes live and kept
// valid across any preloader hook-chain updates.
void* g_playOriginalRaw = nullptr;
void* g_sourceOriginalRaw = nullptr;
void* g_listenerOriginalRaw = nullptr;
std::atomic<GetChannelModeFn> g_getChannelMode{nullptr};
std::atomic<GetSoundNameFn> g_getSoundName{nullptr};
std::atomic<bool> g_installed{false};
std::atomic<void*> g_latestSystem{nullptr};
std::atomic<std::uint64_t> g_playCalls{0};
std::atomic<std::uint64_t> g_sourceUpdates{0};
std::atomic<std::uint64_t> g_listenerUpdates{0};
std::atomic<std::uintptr_t> g_lastChannel{0};
std::atomic<float> g_sourceX{0.0f}, g_sourceY{0.0f}, g_sourceZ{0.0f};
std::atomic<float> g_listenerX{0.0f}, g_listenerY{0.0f}, g_listenerZ{0.0f};
std::atomic<float> g_listenerVx{0.0f}, g_listenerVy{0.0f}, g_listenerVz{0.0f};
std::atomic<float> g_listenerForwardX{0.0f}, g_listenerForwardY{0.0f}, g_listenerForwardZ{1.0f};
std::atomic<float> g_listenerUpX{0.0f}, g_listenerUpY{1.0f}, g_listenerUpZ{0.0f};
std::atomic<bool> g_listenerOrientationValid{false};
std::atomic<std::uint64_t> g_listenerPoseSequence{0};
std::atomic<std::uint64_t> g_uiSoundCalls{0};
std::atomic<std::uint64_t> g_world3DCandidates{0};
std::atomic<std::uint64_t> g_unknownModeCalls{0};
std::atomic<std::uint64_t> g_lastUiSoundNs{0};
std::atomic<std::uint64_t> g_lastWorld3DSoundNs{0};
std::atomic<std::uint32_t> g_lastChannelMode{0};
std::atomic<bool> g_modeQueryAvailable{false};
std::atomic<bool> g_soundNameQueryAvailable{false};

bool normalizeListenerBasis(const FmodVector* forward, const FmodVector* up,
                            FmodListenerPose& pose) noexcept {
    if (forward == nullptr || up == nullptr ||
        !std::isfinite(forward->x) || !std::isfinite(forward->y) ||
        !std::isfinite(forward->z) || !std::isfinite(up->x) ||
        !std::isfinite(up->y) || !std::isfinite(up->z)) {
        return false;
    }
    const double fLen2 = static_cast<double>(forward->x) * forward->x +
                         static_cast<double>(forward->y) * forward->y +
                         static_cast<double>(forward->z) * forward->z;
    if (!std::isfinite(fLen2) || fLen2 < 1.0e-8) return false;
    const double invFLen = 1.0 / std::sqrt(fLen2);
    const double fx = forward->x * invFLen;
    const double fy = forward->y * invFLen;
    const double fz = forward->z * invFLen;
    const double projection = up->x * fx + up->y * fy + up->z * fz;
    const double ux = up->x - projection * fx;
    const double uy = up->y - projection * fy;
    const double uz = up->z - projection * fz;
    const double uLen2 = ux * ux + uy * uy + uz * uz;
    if (!std::isfinite(uLen2) || uLen2 < 1.0e-8) return false;
    const double invULen = 1.0 / std::sqrt(uLen2);
    pose.forwardX = static_cast<float>(fx);
    pose.forwardY = static_cast<float>(fy);
    pose.forwardZ = static_cast<float>(fz);
    pose.upX = static_cast<float>(ux * invULen);
    pose.upY = static_cast<float>(uy * invULen);
    pose.upZ = static_cast<float>(uz * invULen);
    return true;
}

void publishListenerPose(const FmodVector& position, const FmodVector* velocity,
                         const FmodVector* forward, const FmodVector* up) noexcept {
    std::uint64_t seq = g_listenerPoseSequence.load(std::memory_order_relaxed);
    if ((seq & 1u) != 0 || !g_listenerPoseSequence.compare_exchange_strong(
            seq, seq + 1u, std::memory_order_acquire, std::memory_order_relaxed)) {
        return; // Another listener update is in flight; keep the last coherent pose.
    }
    g_listenerX.store(position.x, std::memory_order_relaxed);
    g_listenerY.store(position.y, std::memory_order_relaxed);
    g_listenerZ.store(position.z, std::memory_order_relaxed);
    if (velocity != nullptr && std::isfinite(velocity->x) &&
        std::isfinite(velocity->y) && std::isfinite(velocity->z)) {
        g_listenerVx.store(velocity->x, std::memory_order_relaxed);
        g_listenerVy.store(velocity->y, std::memory_order_relaxed);
        g_listenerVz.store(velocity->z, std::memory_order_relaxed);
    } else {
        g_listenerVx.store(0.0f, std::memory_order_relaxed);
        g_listenerVy.store(0.0f, std::memory_order_relaxed);
        g_listenerVz.store(0.0f, std::memory_order_relaxed);
    }
    FmodListenerPose pose{};
    const bool orientationValid = normalizeListenerBasis(forward, up, pose);
    if (orientationValid) {
        g_listenerForwardX.store(pose.forwardX, std::memory_order_relaxed);
        g_listenerForwardY.store(pose.forwardY, std::memory_order_relaxed);
        g_listenerForwardZ.store(pose.forwardZ, std::memory_order_relaxed);
        g_listenerUpX.store(pose.upX, std::memory_order_relaxed);
        g_listenerUpY.store(pose.upY, std::memory_order_relaxed);
        g_listenerUpZ.store(pose.upZ, std::memory_order_relaxed);
    }
    g_listenerOrientationValid.store(orientationValid, std::memory_order_relaxed);
    g_listenerPoseSequence.store(seq + 2u, std::memory_order_release);
}

// Lock-free seqlock ring of newly spawned explicit 3D channels so multi-sound bursts
// in the same game tick never overwrite each other before game-thread adoption.
constexpr std::size_t kPendingChannelRing = 64;
struct PendingChannelEntry {
    std::atomic<std::uint64_t> stamp{0};
    std::atomic<std::uintptr_t> channel{0};
};
std::array<PendingChannelEntry, kPendingChannelRing> g_pendingChannels{};
std::atomic<std::uint64_t> g_pendingChannelSeq{0};
std::atomic<std::uint64_t> g_lastDrainedChannelSeq{0};

void recordPendingChannel(std::uintptr_t ch) noexcept {
    if (ch == 0) return;
    const std::uint64_t seq =
        g_pendingChannelSeq.fetch_add(1, std::memory_order_relaxed) + 1u;
    PendingChannelEntry& e = g_pendingChannels[seq % kPendingChannelRing];
    e.stamp.store(seq * 2u - 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    e.channel.store(ch, std::memory_order_relaxed);
    e.stamp.store(seq * 2u, std::memory_order_release);
}

// Lock-free recent per-channel 3D kinematics cache populated in set3DAttributesDetour
// (zero allocation, zero locks) and consumed on the game thread for occlusion + Doppler.
constexpr std::size_t kChannelPosRing = 64;
struct ChannelPosEntry {
    std::atomic<std::uint64_t> stamp{0}; // odd while writing, even (seq*2) when committed
    std::atomic<std::uintptr_t> channel{0};
    std::atomic<float> x{0.0f};
    std::atomic<float> y{0.0f};
    std::atomic<float> z{0.0f};
    std::atomic<float> vx{0.0f};
    std::atomic<float> vy{0.0f};
    std::atomic<float> vz{0.0f};
    std::atomic<bool> hasVel{false};
    std::atomic<double> timeSec{0.0};
};
std::array<ChannelPosEntry, kChannelPosRing> g_channelPos{};
std::atomic<std::uint64_t> g_lastDrainedSeq{0};

// Lock-free recent per-channel sound-name cache for the accessibility sound
// visualization: written once per explicit 3D channel in playSoundDetour, read
// on the game thread to class dots by sound type. Seqlock like the kinematics
// ring above; payload bytes are atomic so a reader never sees a torn name.
constexpr std::size_t kChannelNameRing = 64;
constexpr std::size_t kChannelNameChars = 96;
struct ChannelNameEntry {
    std::atomic<std::uint64_t> stamp{0}; // odd while writing, even (seq*2) when committed
    std::atomic<std::uintptr_t> channel{0};
    std::array<std::atomic<char>, kChannelNameChars> name{};
};
std::array<ChannelNameEntry, kChannelNameRing> g_channelNames{};
std::atomic<std::uint64_t> g_channelNameSeq{0};

void recordChannelName(std::uintptr_t ch, const char* name) noexcept {
    if (ch == 0 || name == nullptr || name[0] == '\0') return;
    const std::uint64_t seq =
        g_channelNameSeq.fetch_add(1, std::memory_order_relaxed) + 1u;
    ChannelNameEntry& e = g_channelNames[seq % kChannelNameRing];
    e.stamp.store(seq * 2u - 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    e.channel.store(ch, std::memory_order_relaxed);
    std::size_t len = 0;
    while (len < kChannelNameChars && name[len] != '\0') ++len;
    for (std::size_t i = 0; i < kChannelNameChars; ++i) {
        e.name[i].store(i < len ? name[i] : '\0', std::memory_order_relaxed);
    }
    e.stamp.store(seq * 2u, std::memory_order_release);
}

void recordChannelKinematics(std::uintptr_t ch, float x, float y, float z,
                             float vx, float vy, float vz, bool hasVel,
                             double timeSec, std::uint64_t seq) noexcept {
    ChannelPosEntry& e = g_channelPos[seq % kChannelPosRing];
    const std::uint64_t odd = seq * 2u - 1u;
    const std::uint64_t even = seq * 2u;
    e.stamp.store(odd, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    e.channel.store(ch, std::memory_order_relaxed);
    e.x.store(x, std::memory_order_relaxed);
    e.y.store(y, std::memory_order_relaxed);
    e.z.store(z, std::memory_order_relaxed);
    e.vx.store(vx, std::memory_order_relaxed);
    e.vy.store(vy, std::memory_order_relaxed);
    e.vz.store(vz, std::memory_order_relaxed);
    e.hasVel.store(hasVel, std::memory_order_relaxed);
    e.timeSec.store(timeSec, std::memory_order_relaxed);
    e.stamp.store(even, std::memory_order_release);
}

// Diagnostics: kept in plain memory instead of being formatted inside install(),
// because install() can run on whichever thread first notices FMOD.
char g_installFailure[128]{};
std::uint32_t g_playWords[8]{};
std::uint32_t g_sourceWords[8]{};
std::uintptr_t g_playAddress = 0;
std::uintptr_t g_sourceAddress = 0;
std::uintptr_t g_listenerAddress = 0;
std::atomic<std::uint64_t> g_fmodBase{0};
std::atomic<std::uint64_t> g_fmodSize{0};

void recordFailure(const char* text) noexcept {
    std::snprintf(g_installFailure, sizeof(g_installFailure), "%s", text);
}

void recordWords(std::uint32_t* destination, const void* function) noexcept {
    if (function == nullptr) {
        std::memset(destination, 0, 8 * sizeof(std::uint32_t));
        return;
    }
    std::memcpy(destination, function, 8 * sizeof(std::uint32_t));
}

std::uintptr_t addressOf(const void* function) noexcept {
    return reinterpret_cast<std::uintptr_t>(function);
}

std::uint64_t monotonicNs() noexcept {
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return static_cast<std::uint64_t>(now.tv_sec) * 1'000'000'000ULL +
           static_cast<std::uint64_t>(now.tv_nsec);
}

void* waitOriginalPtr(void* const* slot) noexcept {
    void* fn = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (fn != nullptr) return fn;
    for (int spin = 0; spin < 4096; ++spin) {
#if defined(__aarch64__)
        asm volatile("yield" ::: "memory");
#endif
        fn = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (fn != nullptr) return fn;
    }
    return nullptr;
}

Result playSoundDetour(void* system, void* sound, void* group, bool paused,
                       void** channelOut) noexcept {
    const auto original =
        reinterpret_cast<PlaySoundFn>(waitOriginalPtr(&g_playOriginalRaw));
    if (!original) {
        if (channelOut) *channelOut = nullptr;
        return 1;
    }
    if (system != nullptr) {
        g_latestSystem.store(system, std::memory_order_release);
    }
    const Result result = original(system, sound, group, paused, channelOut);
    if (!g_installed.load(std::memory_order_acquire)) return result;
    if (result == 0 && channelOut && *channelOut) {
        void* const channel = *channelOut;
        g_playCalls.fetch_add(1, std::memory_order_relaxed);

        unsigned int mode = 0;
        const auto getMode = g_getChannelMode.load(std::memory_order_acquire);
        const bool modeKnown = getMode && getMode(channel, &mode) == 0;
        if (modeKnown) g_lastChannelMode.store(mode, std::memory_order_relaxed);

        char soundName[96]{};
        const auto getName = g_getSoundName.load(std::memory_order_acquire);
        bool nameKnown = false;
        if (getName && sound &&
            getName(sound, soundName, static_cast<int>(sizeof(soundName))) == 0) {
            soundName[sizeof(soundName) - 1] = '\0';
            nameKnown = true;
        }
        const bool uiName = nameKnown && isMenuOrUiSoundId(soundName);
        const bool ui2D = modeKnown && (mode & kFmodMode2D) != 0;
        const bool explicit3D = modeKnown && (mode & kFmodMode3D) != 0 && !(ui2D || uiName);

        // Only explicit 3D world channels may receive per-channel taps or occlusion;
        // 2D, menu, music, and unclassified streams remain untouched.
        if (explicit3D) {
            const auto chBits = reinterpret_cast<std::uintptr_t>(channel);
            g_lastChannel.store(chBits, std::memory_order_relaxed);
            recordPendingChannel(chBits);
            if (nameKnown) recordChannelName(chBits, soundName);
            // ORDER MATTERS. addDSP(-1) appends at the tail, so the first DSP attached
            // sits closest to the source. The tap zeroes this channel whenever HRTF owns
            // the sound and the renderer returns that audio instead. An occlusion/Doppler
            // DSP attached after the tap therefore only ever processed silence: with RT
            // audio on, every sound played unmuffled and without Doppler. Attach occlusion
            // first so its muffle/Doppler shapes exactly the audio the tap hands to the
            // HRTF renderer.
            // The order is fixed at attach time, so it must be correct for BOTH modes, not
            // just the current one: a conditional order would leave every channel attached
            // before RT audio was switched on stuck in the broken order. With HRTF off the
            // tap passes audio through untouched, so this ordering is transparent.
            // Attaching immediately while the new 3D channel is still paused keeps sample
            // zero flowing through the chain, so short one-shot sounds never finish before
            // the next game tick.
            FmodSourceOcclusion::attachIfArmed(system, channel);
            FmodChannelTap::attachFresh(system, channel);
        }

        if (ui2D || uiName) {
            // Defensive guard: if FMOD ever reuses a channel handle from an earlier
            // finished 3D sound for a 2D UI/menu sound, ensure zero 3D taps remain.
            FmodChannelTap::detachChannel(channel);
            FmodSourceOcclusion::detach(channel);
            g_uiSoundCalls.fetch_add(1, std::memory_order_relaxed);
            g_lastUiSoundNs.store(monotonicNs(), std::memory_order_relaxed);
        } else if (explicit3D) {
            g_world3DCandidates.fetch_add(1, std::memory_order_relaxed);
            g_lastWorld3DSoundNs.store(monotonicNs(), std::memory_order_relaxed);
        } else {
            g_unknownModeCalls.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return result;
}

Result set3DAttributesDetour(void* control, const FmodVector* position,
                             const FmodVector* velocity) noexcept {
    const auto original =
        reinterpret_cast<Set3DAttributesFn>(waitOriginalPtr(&g_sourceOriginalRaw));
    if (!original) return 0;
    FmodVector redirected{};
    const FmodVector* forwardedPosition = position;
    if (control != nullptr && position != nullptr &&
        FmodSourceOcclusion::rtAudioRedirectPosition(
            control, redirected.x, redirected.y, redirected.z)) {
        forwardedPosition = &redirected;
    }
    const Result result = original(control, forwardedPosition, velocity);
    if (!g_installed.load(std::memory_order_acquire)) return result;
    // Preserve the game's real source coordinates in the kinematics cache even though
    // the FMOD call above receives RT Audio's ray-cast reflected position.
    if (result == 0 && position) {
        g_sourceX.store(position->x, std::memory_order_relaxed);
        g_sourceY.store(position->y, std::memory_order_relaxed);
        g_sourceZ.store(position->z, std::memory_order_relaxed);
        const std::uint64_t seq = g_sourceUpdates.fetch_add(1, std::memory_order_relaxed) + 1;
        if (control != nullptr && std::isfinite(position->x) &&
            std::isfinite(position->y) && std::isfinite(position->z)) {
            float vx = 0.0f, vy = 0.0f, vz = 0.0f;
            bool hasVel = false;
            if (velocity != nullptr && std::isfinite(velocity->x) &&
                std::isfinite(velocity->y) && std::isfinite(velocity->z)) {
                vx = velocity->x;
                vy = velocity->y;
                vz = velocity->z;
                hasVel = true;
            }
            const double nowSec = static_cast<double>(monotonicNs()) * 1.0e-9;
            recordChannelKinematics(reinterpret_cast<std::uintptr_t>(control),
                                    position->x, position->y, position->z,
                                    vx, vy, vz, hasVel, nowSec, seq);
        }
    }
    return result;
}

Result set3DListenerDetour(void* system, int listener,
                           const FmodVector* position, const FmodVector* velocity,
                           const FmodVector* forward, const FmodVector* up) noexcept {
    const auto original =
        reinterpret_cast<Set3DListenerFn>(waitOriginalPtr(&g_listenerOriginalRaw));
    if (!original) return 0;
    if (system != nullptr) {
        g_latestSystem.store(system, std::memory_order_release);
    }
    const Result result = original(system, listener, position, velocity, forward, up);
    if (!g_installed.load(std::memory_order_acquire)) return result;
    if (result == 0 && position && listener == 0 &&
        std::isfinite(position->x) && std::isfinite(position->y) &&
        std::isfinite(position->z) &&
        std::abs(position->x) < 3.0e7f && std::abs(position->y) < 3.0e7f &&
        std::abs(position->z) < 3.0e7f) {
        publishListenerPose(*position, velocity, forward, up);
        g_listenerUpdates.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

bool installOne(void* target, void* detour, void** originalSlot) noexcept {
    return target && sprbedrock::memory::hook(target, detour, originalSlot) == 0 &&
           __atomic_load_n(originalSlot, __ATOMIC_ACQUIRE) != nullptr;
}

} // namespace

bool FmodSourceTap::install() noexcept {
    std::lock_guard<std::mutex> lock(g_installMutex);
    if (g_installed.load(std::memory_order_acquire)) return true;

    // Newer Support (1.26.60+): resolve through `FmodLookup`, which falls back to a
    // full-path `dlopen` and finally to a direct read-only ELF `PT_DYNAMIC` lookup so a
    // linker-namespace change (e.g. `nativeLoadMinecraftRuntime` in 1.26.70+) cannot
    // hide the already-mapped `libfmod.so` from `RTLD_NOLOAD`.
    if (!spzr::audio::fmod_lookup::isModuleLoaded("libfmod.so")) {
        recordFailure("libfmod.so not mapped yet (will retry)");
        return false;
    }
    // Take (not create) a linker reference: `retainModule` only ever opens the module
    // that is already mapped, so this cannot introduce a load-order dependency.
    g_library = spzr::audio::fmod_lookup::retainModule("libfmod.so");
    auto resolve = [](const char* name) -> void* {
        return spzr::audio::fmod_lookup::resolveModuleSymbol(name, "libfmod.so");
    };
    void* play = resolve(kPlaySoundName);
    void* source3D = resolve(kSetSource3DName);
    void* listener3D = resolve(kSetListener3DName);
    void* getMode = resolve(kGetChannelModeName); // optional classification telemetry
    void* getSoundName = resolve(kGetSoundNameName); // optional UI-ID blacklist
    if (!play || !source3D || !listener3D) {
        // This used to fail silently, which made "FMOD present but wrappers could
        // not be resolved" impossible to act on. Name the missing symbols: a bare
        // version bump usually renames one or two of them, and knowing which is the
        // difference between a one-line fix and another round of guessing.
        SPZR_LOGW("FMOD tap: missing exported wrapper(s) playSound={} set3DAttributes={} "
                  "set3DListenerAttributes={} (libfmod.so is mapped, so this is a symbol "
                  "name/version mismatch, not a load-order problem)",
                  play != nullptr, source3D != nullptr, listener3D != nullptr);
        return false;
    }

    g_playAddress = addressOf(play);
    g_sourceAddress = addressOf(source3D);
    g_listenerAddress = addressOf(listener3D);
    recordWords(g_playWords, play);
    recordWords(g_sourceWords, source3D);

    // Publish optional classification exports before any detour goes live.
    g_getChannelMode.store(reinterpret_cast<GetChannelModeFn>(getMode), std::memory_order_release);
    g_getSoundName.store(reinterpret_cast<GetSoundNameFn>(getSoundName), std::memory_order_release);
    g_modeQueryAvailable.store(getMode != nullptr, std::memory_order_relaxed);
    g_soundNameQueryAvailable.store(getSoundName != nullptr, std::memory_order_relaxed);

    __atomic_store_n(&g_playOriginalRaw, nullptr, __ATOMIC_RELEASE);
    __atomic_store_n(&g_sourceOriginalRaw, nullptr, __ATOMIC_RELEASE);
    __atomic_store_n(&g_listenerOriginalRaw, nullptr, __ATOMIC_RELEASE);

    if (!installOne(play, reinterpret_cast<void*>(&playSoundDetour), &g_playOriginalRaw)) {
        recordFailure("playSound detour refused");
        SPZR_LOGW("FMOD tap: detour install failed on playSound at {} (see prologue words)",
                  play);
        return false;
    }
    if (!installOne(source3D, reinterpret_cast<void*>(&set3DAttributesDetour), &g_sourceOriginalRaw)) {
        recordFailure("set3DAttributes detour refused");
        SPZR_LOGW("FMOD tap: detour install failed on set3DAttributes at {} (see prologue words)",
                  source3D);
        sprbedrock::memory::unhook(play, reinterpret_cast<void*>(&playSoundDetour));
        __atomic_store_n(&g_playOriginalRaw, nullptr, __ATOMIC_RELEASE);
        return false;
    }
    if (!installOne(listener3D, reinterpret_cast<void*>(&set3DListenerDetour), &g_listenerOriginalRaw)) {
        recordFailure("set3DListenerAttributes detour refused");
        SPZR_LOGW("FMOD tap: detour install failed on set3DListenerAttributes at {} "
                  "(see prologue words)", listener3D);
        sprbedrock::memory::unhook(source3D, reinterpret_cast<void*>(&set3DAttributesDetour));
        sprbedrock::memory::unhook(play, reinterpret_cast<void*>(&playSoundDetour));
        __atomic_store_n(&g_sourceOriginalRaw, nullptr, __ATOMIC_RELEASE);
        __atomic_store_n(&g_playOriginalRaw, nullptr, __ATOMIC_RELEASE);
        return false;
    }

    g_playTarget = play;
    g_sourceTarget = source3D;
    g_listenerTarget = listener3D;
    g_installed.store(true, std::memory_order_release);
    recordFailure("");
    return true;
}

void FmodSourceTap::uninstall() noexcept {
    std::lock_guard<std::mutex> lock(g_installMutex);
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) return;
    if (g_listenerTarget) sprbedrock::memory::unhook(g_listenerTarget, reinterpret_cast<void*>(&set3DListenerDetour));
    if (g_sourceTarget) sprbedrock::memory::unhook(g_sourceTarget, reinterpret_cast<void*>(&set3DAttributesDetour));
    if (g_playTarget) sprbedrock::memory::unhook(g_playTarget, reinterpret_cast<void*>(&playSoundDetour));
    g_listenerTarget = g_sourceTarget = g_playTarget = nullptr;
    __atomic_store_n(&g_listenerOriginalRaw, nullptr, __ATOMIC_RELEASE);
    __atomic_store_n(&g_sourceOriginalRaw, nullptr, __ATOMIC_RELEASE);
    __atomic_store_n(&g_playOriginalRaw, nullptr, __ATOMIC_RELEASE);
    g_lastChannel.store(0, std::memory_order_relaxed);
    g_lastDrainedChannelSeq.store(
        g_pendingChannelSeq.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_getChannelMode.store(nullptr, std::memory_order_release);
    g_getSoundName.store(nullptr, std::memory_order_release);
    g_modeQueryAvailable.store(false, std::memory_order_relaxed);
    g_soundNameQueryAvailable.store(false, std::memory_order_relaxed);
    if (g_library != nullptr) {
        dlclose(g_library);
        g_library = nullptr;
    }
}

void* FmodSourceTap::latestChannel() noexcept {
    return reinterpret_cast<void*>(g_lastChannel.load(std::memory_order_relaxed));
}

void* FmodSourceTap::consumePendingChannel() noexcept {
    const std::uint64_t latest = g_pendingChannelSeq.load(std::memory_order_acquire);
    std::uint64_t last = g_lastDrainedChannelSeq.load(std::memory_order_relaxed);
    if (latest <= last) return nullptr;
    const std::uint64_t first = (latest - last > kPendingChannelRing)
        ? (latest - kPendingChannelRing + 1u)
        : (last + 1u);
    for (std::uint64_t seq = first; seq <= latest; ++seq) {
        const PendingChannelEntry& e = g_pendingChannels[seq % kPendingChannelRing];
        const std::uint64_t expected = seq * 2u;
        const std::uint64_t s1 = e.stamp.load(std::memory_order_acquire);
        if (s1 != expected) continue;
        const std::uintptr_t ch = e.channel.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const std::uint64_t s2 = e.stamp.load(std::memory_order_relaxed);
        if (s2 == expected && ch != 0) {
            g_lastDrainedChannelSeq.store(seq, std::memory_order_release);
            return reinterpret_cast<void*>(ch);
        }
    }
    g_lastDrainedChannelSeq.store(latest, std::memory_order_release);
    return nullptr;
}

void FmodSourceTap::drainPendingChannels(
    void (*visitor)(void* channel) noexcept) noexcept {
    if (visitor == nullptr) return;
    const std::uint64_t latest = g_pendingChannelSeq.load(std::memory_order_acquire);
    const std::uint64_t last = g_lastDrainedChannelSeq.load(std::memory_order_relaxed);
    if (latest <= last) return;
    const std::uint64_t first = (latest - last > kPendingChannelRing)
        ? (latest - kPendingChannelRing + 1u)
        : (last + 1u);
    for (std::uint64_t seq = first; seq <= latest; ++seq) {
        const PendingChannelEntry& e = g_pendingChannels[seq % kPendingChannelRing];
        const std::uint64_t expected = seq * 2u;
        const std::uint64_t s1 = e.stamp.load(std::memory_order_acquire);
        if (s1 != expected) continue;
        const std::uintptr_t ch = e.channel.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const std::uint64_t s2 = e.stamp.load(std::memory_order_relaxed);
        if (s2 == expected && ch != 0) {
            visitor(reinterpret_cast<void*>(ch));
        }
    }
    g_lastDrainedChannelSeq.store(latest, std::memory_order_release);
}

void* FmodSourceTap::latestSystem() noexcept {
    return g_latestSystem.load(std::memory_order_acquire);
}

bool FmodSourceTap::uiRecentlyPlayed(std::uint64_t windowNs) noexcept {
    const std::uint64_t last = g_lastUiSoundNs.load(std::memory_order_relaxed);
    if (last == 0) return false;
    const std::uint64_t now = monotonicNs();
    if (now < last) return false;      // clock went backwards; treat as quiet
    return (now - last) <= windowNs;
}

std::uint64_t FmodSourceTap::nowMonotonicNs() noexcept { return monotonicNs(); }

FmodListenerPose FmodSourceTap::listenerPose() noexcept {
    for (int attempt = 0; attempt < 4; ++attempt) {
        const std::uint64_t seq1 = g_listenerPoseSequence.load(std::memory_order_acquire);
        if ((seq1 & 1u) != 0) continue;
        FmodListenerPose pose;
        pose.x = g_listenerX.load(std::memory_order_relaxed);
        pose.y = g_listenerY.load(std::memory_order_relaxed);
        pose.z = g_listenerZ.load(std::memory_order_relaxed);
        pose.vx = g_listenerVx.load(std::memory_order_relaxed);
        pose.vy = g_listenerVy.load(std::memory_order_relaxed);
        pose.vz = g_listenerVz.load(std::memory_order_relaxed);
        pose.forwardX = g_listenerForwardX.load(std::memory_order_relaxed);
        pose.forwardY = g_listenerForwardY.load(std::memory_order_relaxed);
        pose.forwardZ = g_listenerForwardZ.load(std::memory_order_relaxed);
        pose.upX = g_listenerUpX.load(std::memory_order_relaxed);
        pose.upY = g_listenerUpY.load(std::memory_order_relaxed);
        pose.upZ = g_listenerUpZ.load(std::memory_order_relaxed);
        pose.hasOrientation = g_listenerOrientationValid.load(std::memory_order_relaxed);
        const std::uint64_t seq2 = g_listenerPoseSequence.load(std::memory_order_acquire);
        if (seq1 == seq2) return pose;
    }
    return {};
}

std::uint64_t FmodSourceTap::lastUiSoundNs() noexcept {
    return g_lastUiSoundNs.load(std::memory_order_relaxed);
}

std::uint64_t FmodSourceTap::lastWorld3DSoundNs() noexcept {
    return g_lastWorld3DSoundNs.load(std::memory_order_relaxed);
}

void FmodSourceTap::clearWorldActivity() noexcept {
    g_lastWorld3DSoundNs.store(0, std::memory_order_relaxed);
    g_lastChannel.store(0, std::memory_order_relaxed);
    g_listenerOrientationValid.store(false, std::memory_order_relaxed);
    g_lastDrainedChannelSeq.store(
        g_pendingChannelSeq.load(std::memory_order_acquire), std::memory_order_release);
    g_lastDrainedSeq.store(
        g_sourceUpdates.load(std::memory_order_acquire), std::memory_order_release);
}

#if defined(SPZR_HOST_TEST)
void FmodSourceTap::noteUiSoundForTest() noexcept {
    g_uiSoundCalls.fetch_add(1, std::memory_order_relaxed);
    g_lastUiSoundNs.store(monotonicNs(), std::memory_order_relaxed);
}

void FmodSourceTap::noteWorld3DSoundForTest() noexcept {
    g_world3DCandidates.fetch_add(1, std::memory_order_relaxed);
    g_lastWorld3DSoundNs.store(monotonicNs(), std::memory_order_relaxed);
}

void FmodSourceTap::resetUiGateForTest() noexcept {
    g_lastUiSoundNs.store(0, std::memory_order_relaxed);
    g_lastWorld3DSoundNs.store(0, std::memory_order_relaxed);
    FmodChannelTap::resetActiveAudioForTest();
}

void FmodSourceTap::recordWorld3DChannelForTest(void* channel) noexcept {
    const auto bits = reinterpret_cast<std::uintptr_t>(channel);
    if (bits == 0) return;
    g_lastChannel.store(bits, std::memory_order_relaxed);
    recordPendingChannel(bits);
    g_world3DCandidates.fetch_add(1, std::memory_order_relaxed);
    g_lastWorld3DSoundNs.store(monotonicNs(), std::memory_order_relaxed);
}

void FmodSourceTap::recordChannel3DForTest(void* channel, float x, float y, float z,
                                           float vx, float vy, float vz, bool hasVel,
                                           double timeSec) noexcept {
    const auto bits = reinterpret_cast<std::uintptr_t>(channel);
    if (bits == 0) return;
    g_sourceX.store(x, std::memory_order_relaxed);
    g_sourceY.store(y, std::memory_order_relaxed);
    g_sourceZ.store(z, std::memory_order_relaxed);
    const std::uint64_t seq = g_sourceUpdates.fetch_add(1, std::memory_order_relaxed) + 1u;
    recordChannelKinematics(bits, x, y, z, vx, vy, vz, hasVel, timeSec, seq);
}

void FmodSourceTap::recordListenerPoseForTest(const FmodListenerPose& pose) noexcept {
    const FmodVector position{pose.x, pose.y, pose.z};
    const FmodVector velocity{pose.vx, pose.vy, pose.vz};
    const FmodVector forward{pose.forwardX, pose.forwardY, pose.forwardZ};
    const FmodVector up{pose.upX, pose.upY, pose.upZ};
    publishListenerPose(position, &velocity,
                        pose.hasOrientation ? &forward : nullptr,
                        pose.hasOrientation ? &up : nullptr);
}

void FmodSourceTap::resetChannelRingsForTest() noexcept {
    g_lastDrainedChannelSeq.store(
        g_pendingChannelSeq.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_lastDrainedSeq.store(
        g_sourceUpdates.load(std::memory_order_relaxed), std::memory_order_relaxed);
}
#endif

bool FmodSourceTap::installed() noexcept {
    return g_installed.load(std::memory_order_acquire);
}

bool FmodSourceTap::findChannelKinematics(void* channel,
                                          FmodChannelKinematics& out) noexcept {
    if (channel == nullptr) return false;
    const auto target = reinterpret_cast<std::uintptr_t>(channel);
    std::uint64_t bestStamp = 0;
    bool found = false;
    for (const ChannelPosEntry& e : g_channelPos) {
        const std::uint64_t s1 = e.stamp.load(std::memory_order_acquire);
        if (s1 == 0 || (s1 & 1u) != 0u || s1 <= bestStamp) continue;
        const std::uintptr_t ch = e.channel.load(std::memory_order_relaxed);
        FmodChannelKinematics cand{};
        cand.x = e.x.load(std::memory_order_relaxed);
        cand.y = e.y.load(std::memory_order_relaxed);
        cand.z = e.z.load(std::memory_order_relaxed);
        cand.vx = e.vx.load(std::memory_order_relaxed);
        cand.vy = e.vy.load(std::memory_order_relaxed);
        cand.vz = e.vz.load(std::memory_order_relaxed);
        cand.hasVelocity = e.hasVel.load(std::memory_order_relaxed);
        cand.timeSeconds = e.timeSec.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const std::uint64_t s2 = e.stamp.load(std::memory_order_relaxed);
        if (s1 == s2 && ch == target) {
            bestStamp = s1;
            out = cand;
            found = true;
        }
    }
    return found;
}

bool FmodSourceTap::channel3DMinMaxDistance(void* channel, float& minDistance,
                                            float& maxDistance) noexcept {
    if (channel == nullptr) return false;
    static std::atomic<Get3DMinMaxDistanceFn> getDistanceRange{nullptr};
    auto get = getDistanceRange.load(std::memory_order_acquire);
    if (get == nullptr) {
        get = reinterpret_cast<Get3DMinMaxDistanceFn>(
            spzr::audio::fmod_lookup::resolveModuleSymbol(
                kGet3DMinMaxDistanceName, "libfmod.so"));
        if (get == nullptr) return false;
        Get3DMinMaxDistanceFn expected = nullptr;
        getDistanceRange.compare_exchange_strong(expected, get,
                                                  std::memory_order_release,
                                                  std::memory_order_relaxed);
        if (expected != nullptr) get = expected;
    }
    float queriedMin = 0.0f;
    float queriedMax = 0.0f;
    if (get(channel, &queriedMin, &queriedMax) != 0 ||
        !std::isfinite(queriedMin) || !std::isfinite(queriedMax) ||
        queriedMin <= 1.0e-4f || queriedMax < queriedMin) {
        return false;
    }
    minDistance = std::clamp(queriedMin, 1.0e-3f, 1.0e7f);
    maxDistance = std::clamp(queriedMax, minDistance, 1.0e7f);
    return true;
}

bool FmodSourceTap::applyRtAudioPosition(void* channel, float x, float y,
                                          float z) noexcept {
    if (!g_installed.load(std::memory_order_acquire) || channel == nullptr ||
        !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return false;
    const auto original =
        reinterpret_cast<Set3DAttributesFn>(waitOriginalPtr(&g_sourceOriginalRaw));
    if (original == nullptr) return false;
    FmodVector position{x, y, z};
    FmodVector velocity{};
    FmodChannelKinematics kin{};
    if (findChannelKinematics(channel, kin) && kin.hasVelocity &&
        std::isfinite(kin.vx) && std::isfinite(kin.vy) && std::isfinite(kin.vz)) {
        velocity = {kin.vx, kin.vy, kin.vz};
    }
    return original(channel, &position, &velocity) == 0;
}

bool FmodSourceTap::findChannelPosition(void* channel, float& x, float& y, float& z) noexcept {
    FmodChannelKinematics kin{};
    if (!findChannelKinematics(channel, kin)) return false;
    x = kin.x;
    y = kin.y;
    z = kin.z;
    return true;
}

bool FmodSourceTap::findChannelSoundName(void* channel, char* out, int capacity) noexcept {
    if (channel == nullptr || out == nullptr || capacity <= 0) return false;
    const auto target = reinterpret_cast<std::uintptr_t>(channel);
    std::uint64_t bestStamp = 0;
    bool found = false;
    for (const ChannelNameEntry& e : g_channelNames) {
        const std::uint64_t s1 = e.stamp.load(std::memory_order_acquire);
        if (s1 == 0 || (s1 & 1u) != 0u || s1 <= bestStamp) continue;
        const std::uintptr_t ch = e.channel.load(std::memory_order_relaxed);
        char cand[kChannelNameChars]{};
        for (std::size_t i = 0; i < kChannelNameChars; ++i)
            cand[i] = e.name[i].load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const std::uint64_t s2 = e.stamp.load(std::memory_order_relaxed);
        if (s1 == s2 && ch == target) {
            bestStamp = s1;
            std::snprintf(out, static_cast<std::size_t>(capacity), "%s", cand);
            found = true;
        }
    }
    return found;
}

void FmodSourceTap::drainChannelKinematics(
    void (*visitor)(void* channel, const FmodChannelKinematics& kin) noexcept) noexcept {
    if (visitor == nullptr) return;
    const std::uint64_t latest = g_sourceUpdates.load(std::memory_order_acquire);
    const std::uint64_t last = g_lastDrainedSeq.load(std::memory_order_relaxed);
    if (latest <= last) return;
    const std::uint64_t first =
        (latest - last > kChannelPosRing) ? (latest - kChannelPosRing + 1u) : (last + 1u);
    for (std::uint64_t seq = first; seq <= latest; ++seq) {
        const ChannelPosEntry& e = g_channelPos[seq % kChannelPosRing];
        const std::uint64_t expected = seq * 2u;
        const std::uint64_t s1 = e.stamp.load(std::memory_order_acquire);
        if (s1 != expected) continue;
        const std::uintptr_t ch = e.channel.load(std::memory_order_relaxed);
        FmodChannelKinematics kin{};
        kin.x = e.x.load(std::memory_order_relaxed);
        kin.y = e.y.load(std::memory_order_relaxed);
        kin.z = e.z.load(std::memory_order_relaxed);
        kin.vx = e.vx.load(std::memory_order_relaxed);
        kin.vy = e.vy.load(std::memory_order_relaxed);
        kin.vz = e.vz.load(std::memory_order_relaxed);
        kin.hasVelocity = e.hasVel.load(std::memory_order_relaxed);
        kin.timeSeconds = e.timeSec.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const std::uint64_t s2 = e.stamp.load(std::memory_order_relaxed);
        if (s2 == expected && ch != 0) {
            visitor(reinterpret_cast<void*>(ch), kin);
        }
    }
    g_lastDrainedSeq.store(latest, std::memory_order_release);
}

void FmodSourceTap::drainChannelPositions(
    void (*visitor)(void* channel, float x, float y, float z) noexcept) noexcept {
    if (visitor == nullptr) return;
    const std::uint64_t latest = g_sourceUpdates.load(std::memory_order_acquire);
    const std::uint64_t last = g_lastDrainedSeq.load(std::memory_order_relaxed);
    if (latest <= last) return;
    const std::uint64_t first =
        (latest - last > kChannelPosRing) ? (latest - kChannelPosRing + 1u) : (last + 1u);
    for (std::uint64_t seq = first; seq <= latest; ++seq) {
        const ChannelPosEntry& e = g_channelPos[seq % kChannelPosRing];
        const std::uint64_t expected = seq * 2u;
        const std::uint64_t s1 = e.stamp.load(std::memory_order_acquire);
        if (s1 != expected) continue;
        const std::uintptr_t ch = e.channel.load(std::memory_order_relaxed);
        const float px = e.x.load(std::memory_order_relaxed);
        const float py = e.y.load(std::memory_order_relaxed);
        const float pz = e.z.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const std::uint64_t s2 = e.stamp.load(std::memory_order_relaxed);
        if (s2 == expected && ch != 0) {
            visitor(reinterpret_cast<void*>(ch), px, py, pz);
        }
    }
    g_lastDrainedSeq.store(latest, std::memory_order_release);
}

FmodSourceTapSnapshot FmodSourceTap::snapshot() noexcept {
    FmodSourceTapSnapshot snapshot;
    snapshot.playSoundCalls = g_playCalls.load(std::memory_order_relaxed);
    snapshot.positionedSources = g_sourceUpdates.load(std::memory_order_relaxed);
    snapshot.listenerUpdates = g_listenerUpdates.load(std::memory_order_relaxed);
    snapshot.lastChannel = g_lastChannel.load(std::memory_order_relaxed);
    snapshot.sourceX = g_sourceX.load(std::memory_order_relaxed);
    snapshot.sourceY = g_sourceY.load(std::memory_order_relaxed);
    snapshot.sourceZ = g_sourceZ.load(std::memory_order_relaxed);
    snapshot.listenerX = g_listenerX.load(std::memory_order_relaxed);
    snapshot.listenerY = g_listenerY.load(std::memory_order_relaxed);
    snapshot.listenerZ = g_listenerZ.load(std::memory_order_relaxed);
    snapshot.listenerVx = g_listenerVx.load(std::memory_order_relaxed);
    snapshot.listenerVy = g_listenerVy.load(std::memory_order_relaxed);
    snapshot.listenerVz = g_listenerVz.load(std::memory_order_relaxed);
    snapshot.listenerPose = listenerPose();
    snapshot.uiSoundCalls = g_uiSoundCalls.load(std::memory_order_relaxed);
    snapshot.explicit3DWorldCandidates = g_world3DCandidates.load(std::memory_order_relaxed);
    snapshot.unknownModeCalls = g_unknownModeCalls.load(std::memory_order_relaxed);
    snapshot.lastUiSoundNs = g_lastUiSoundNs.load(std::memory_order_relaxed);
    snapshot.lastChannelMode = g_lastChannelMode.load(std::memory_order_relaxed);
    snapshot.modeQueryAvailable = g_modeQueryAvailable.load(std::memory_order_relaxed);
    snapshot.soundNameQueryAvailable = g_soundNameQueryAvailable.load(std::memory_order_relaxed);
    std::snprintf(snapshot.installFailure, sizeof(snapshot.installFailure), "%s",
                  g_installFailure);
    std::memcpy(snapshot.playSoundWords, g_playWords, sizeof(snapshot.playSoundWords));
    std::memcpy(snapshot.set3DAttributesWords, g_sourceWords,
                sizeof(snapshot.set3DAttributesWords));
    snapshot.playSoundAddress = g_playAddress;
    snapshot.set3DAttributesAddress = g_sourceAddress;
    snapshot.listenerAddress = g_listenerAddress;
    return snapshot;
}

} // namespace sprbedrock::audio
