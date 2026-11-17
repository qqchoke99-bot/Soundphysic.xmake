#include "bedrock/BedrockRuntime.hpp"
#include "audio/FmodSourceTap.hpp"
#include "audio/FmodMasterEfxBridge.hpp"
#include "audio/FmodChannelTap.hpp"
#include "audio/FmodSourceOcclusion.hpp"
#include "bedrock/FeatureState.hpp"

#include <pl/Logger.hpp>
#include "bedrock/InlineHook.hpp"
#include "bedrock/SignatureResolver.hpp"
#include "spr/EnvironmentRaycaster.hpp"
#include "spr/SppRoomMeasurement.hpp"
#include "bedrock/GamePosition.hpp"
#include "sprz/DiagLog.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>

namespace sprbedrock::bedrock {
namespace {
using ClientUpdateFn = void* (*)(void* self, bool value);
using VtableGetterFn = void* (*)(void* self);
using SolidFn = BedrockBlockWorld::SolidFn;

constexpr std::size_t kClientInstanceGetRegionSlot = 31;
constexpr std::size_t kClientInstanceGetLocalPlayerSlot = 32;
constexpr std::size_t kActorStateVectorComponentOffset = 0x208;
constexpr double kEyeHeight = 1.62;
constexpr double kWorldLimit = 30'000'000.0;

// These signatures were uniquely scanned against the 1.26.52.03 AArch64 game
// library in the existing workspace audit. Unknown builds fail closed.
// ClientInstanceUpdate: the prologue's store-pair count moves between patch builds,
// which silently breaks a rigid STP count. The alternates keep the same fixed core
// (MRS x25 TPIDR_EL0 canary load, mov x19/x0, mov w20/w1) and the same strict LDR
// tail, so a near-twin function with a different tail still cannot match.
// Cross-checked against the Resound dictionary, which resolved on 1.26.52.3 with the
// same core/tail and found these three counts to be the only ones in the wild.
constexpr const char* kClientUpdatePatterns[] = {
    // primary: 6 store pairs (1.26.52.3)
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 59 D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
    // 5 store pairs
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 59 D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
    // 7 store pairs
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 "
    "FD 03 00 91 ? ? ? D1 59 D0 3B D5 F3 03 00 AA F4 03 01 2A "
    "? ? ? F9 ? ? ? F8 ? ? ? F9 ? ? ? F9",
};
constexpr std::size_t kClientUpdatePatternCount =
    sizeof(kClientUpdatePatterns) / sizeof(kClientUpdatePatterns[0]);
constexpr const char* kBlockSolidPattern =
    "? ? ? F9 ? ? ? B9 ? ? ? 29 ? ? ? F9 E1 03 08 2A";

std::atomic<BedrockRuntime*> g_runtime{nullptr};
std::atomic<ClientUpdateFn> g_originalUpdate{nullptr};
std::atomic<void*> g_updateTarget{nullptr};
std::atomic<SolidFn> g_solidFunction{nullptr};
std::atomic<bool> g_fmodTapFailureLogged{false};
pl::log::Logger& logger() {
    // Match the in-game mod display name so common launcher Logcat text filters
    // do not hide hook-attach diagnostics under a separate short tag.
    return pl::log::Logger::getOrCreate("Sound Physic Zero Remastered");
}

bool safeRead(const void* remote, void* local, std::size_t bytes) noexcept {
    if (!remote || !local || bytes == 0) return false;
    iovec localVec{local, bytes};
    iovec remoteVec{const_cast<void*>(remote), bytes};
    const long copied = syscall(SYS_process_vm_readv, getpid(), &localVec, 1,
                                &remoteVec, 1, 0);
    return copied == static_cast<long>(bytes);
}

template <typename T>
bool safeField(const void* base, std::size_t offset, T& out) noexcept {
    const auto address = reinterpret_cast<std::uintptr_t>(base) + offset;
    return safeRead(reinterpret_cast<const void*>(address), &out, sizeof(T));
}

void* virtualCall0(void* instance, std::size_t slot) noexcept {
    void** table = nullptr;
    if (!safeRead(instance, &table, sizeof(table)) || !table) return nullptr;
    VtableGetterFn fn = nullptr;
    if (!safeRead(table + slot, &fn, sizeof(fn)) || !fn) return nullptr;
    return fn(instance);
}

void* clientUpdateDetour(void* self, bool value) {
    const ClientUpdateFn original = g_originalUpdate.load(std::memory_order_acquire);
    void* result = original ? original(self, value) : nullptr;
    if (BedrockRuntime* runtime = g_runtime.load(std::memory_order_acquire)) {
        runtime->onClientUpdate(self);
    }
    return result;
}

} // namespace

BedrockRuntime& BedrockRuntime::instance() noexcept {
    static BedrockRuntime runtime;
    return runtime;
}

bool BedrockRuntime::load() noexcept {
    if (loaded_.exchange(true, std::memory_order_acq_rel)) return true;
    stopWatcher_.store(false, std::memory_order_release);
    g_runtime.store(this, std::memory_order_release);
    return true;
}

bool BedrockRuntime::enable() noexcept {
    if (!loaded_.load(std::memory_order_acquire)) return false;
    if (enabled_.exchange(true, std::memory_order_acq_rel)) return true;
    stopWatcher_.store(false, std::memory_order_release);
    if (watcherThread_.joinable()) return true;
    try {
        watcherThread_ = std::thread(&BedrockRuntime::watcher, this);
    } catch (...) {
        enabled_.store(false, std::memory_order_release);
        logger().error("could not start Bedrock attach worker");
        return false;
    }
    return true;
}

bool BedrockRuntime::disable() noexcept {
    enabled_.store(false, std::memory_order_release);
    audio::FmodMasterEfxBridge::stop();
    audio::FmodSourceOcclusion::stop();
    audio::FmodSourceTap::uninstall();
    removeHook();
    world_.clear();
    region_.store(nullptr, std::memory_order_release);
    player_.store(nullptr, std::memory_order_release);
    haveListener_.store(false, std::memory_order_release);
    return true;
}

bool BedrockRuntime::unload() noexcept {
    disable();
    stopWatcher_.store(true, std::memory_order_release);
    if (watcherThread_.joinable() && watcherThread_.get_id() != std::this_thread::get_id()) {
        watcherThread_.join();
    }
    loaded_.store(false, std::memory_order_release);
    g_runtime.store(nullptr, std::memory_order_release);
    return true;
}

void BedrockRuntime::watcher() noexcept {
    while (!stopWatcher_.load(std::memory_order_acquire)) {
        if (enabled_.load(std::memory_order_acquire)) {
            if (!hookInstalled_.load(std::memory_order_acquire)) {
                // Do not gate the signature resolver on dlopen(RTLD_NOLOAD). Android's
                // linker can expose a loaded game library to dl_iterate_phdr while an
                // alias-based NOLOAD open still fails. That made the Bedrock driver
                // silently skip every scan, even though the FMOD side started normally.
                // The resolver itself checks whether libminecraftpe is mapped and emits
                // a rate-limited diagnostic when it is not, so it is safe to retry here.
                installHook();
            }
            // The preloader can become available after the mod has loaded, so the
            // menu registration is retried here rather than only at load time.
            pumpAudioWithoutHook();
            if (!menuRegistered_.load(std::memory_order_acquire) && !menuGaveUp_) {
                if (registerFeatureModules()) {
                    menuRegistered_.store(true, std::memory_order_release);
                    menuGaveUp_ = true; // success: never retry again
                    logger().info("feature module cards registered on retry");
                } else if (++menuAttempts_ >= kMenuAttemptLimit) {
                    menuGaveUp_ = true;
                    logger().warn("feature module cards unavailable after {} attempts; "
                                  "toggles stay at their defaults", menuAttempts_);
                }
            }
        }
        // The diagnostic file is flushed from this thread, so it keeps working even
        // when no game-thread tick exists (unresolved hook, menu only).
        sprz::diag::flushIfDue();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

void BedrockRuntime::dumpDiagnostics(const char* reason) noexcept {
    sprz::diag::dumpState(reason);
    sprz::diag::flushIfDue();
}

// Starts the audio side from the watcher thread. Normally onClientUpdate() drives
// this on the game thread, but that requires the ClientInstance::update hook. The
// FMOD wrappers are found by dlsym on libfmod.so and need no game signature at all,
// so EFX can come up independently of the hook and give us a clean on-device answer
// about whether the acoustic chain works.
void BedrockRuntime::pumpAudioWithoutHook() noexcept {
    if (!enabled_.load(std::memory_order_acquire)) return;
    if (!audio::FmodSourceTap::installed()) {
        if (!audioSelfInitLogged_) {
            void* handle = dlopen("libfmod.so", RTLD_NOW | RTLD_NOLOAD);
            if (handle == nullptr) return; // FMOD not loaded yet; try again later
            dlclose(handle);
            if (audio::FmodSourceTap::install()) {
                audioSelfInitLogged_ = true;
                logger().info("FMOD source taps attached without the world hook "
                              "(playSound, source 3D, listener 3D)");
            } else {
                logger().warn("FMOD present but its wrappers could not be resolved");
            }
        }
        return;
    }
    // Once attached, the game driver owns measured wet parameters.
    if (hookInstalled_.load(std::memory_order_acquire)) return;
    // Fallback attachment only; do not race the measured return blend.
    audioPumpFrame_ += 30;
    audio::FmodMasterEfxBridge::tick(audio::FmodSourceTap::latestSystem(),
                                     FeatureState::instance().get().reverb,
                                     FeatureState::instance().get().echo, 0.35f);
}

bool BedrockRuntime::installHook() noexcept {
    if (hookInstalled_.load(std::memory_order_acquire)) return true;
    // 1) known prologue shapes, 2) structural anchor fallback for the frame driver.
    auto updateMatch = sprbedrock::memory::resolveSignatureVariants(
        kClientUpdatePatterns, kClientUpdatePatternCount, "libminecraftpe.so");
    if (!updateMatch) {
        sprbedrock::memory::AnchorDiagnostic anchors[8]{};
        updateMatch = sprbedrock::memory::resolveByAnchor("libminecraftpe.so", anchors, 8);
        if (updateMatch) {
            logger().info("ClientInstanceUpdate resolved by anchor fallback at 0x{:x} "
                          "(prologue drifted from every known shape)",
                          updateMatch.address);
        }
    } else if (updateMatch.kind == sprbedrock::memory::MatchKind::Variant) {
        logger().info("ClientInstanceUpdate resolved by pattern variant {} at 0x{:x} "
                      "(store-pair count differs from the primary)",
                      updateMatch.variant, updateMatch.address);
    }
    const auto solidMatch = sprbedrock::memory::resolveSignatureEx(
        kBlockSolidPattern, "libminecraftpe.so");
    const std::uintptr_t updateAddress = updateMatch.address;
    const std::uintptr_t solidAddress = solidMatch.address;
    // The frame hook and the world query are INDEPENDENT and must not be gated on each
    // other. Historically a single `if (!updateAddress || !solidAddress) return false;`
    // meant that one missing address disabled both: with BlockSolid = 0x0 on 1.26.52 the
    // frame hook never installed, so the player position was never read, so every
    // acoustic path stayed dead - occlusion, the room measurement, the per-source
    // renderer. One signature took out the entire mod while the log looked like a
    // perfectly ordinary "pattern not found".
    //
    // Now: install the frame hook if the update signature resolved, and attach the
    // world query separately when its own signature did. Each failure is reported on
    // its own terms with the consequence spelled out.
    if (!updateAddress) {
        const auto report = sprbedrock::memory::scanDiagnostics(
            kClientUpdatePatterns[0], "libminecraftpe.so");
        if (!report.moduleFound) {
            if (!diagnosedMissingModule_) {
                diagnosedMissingModule_ = true;
                diagnosedMissingSignature_ = false;
                logger().warn("Bedrock library not mapped yet; hook scan deferred. "
                              "ClientInstanceUpdate=0x{:x} BlockSolid=0x{:x}",
                              updateAddress, solidAddress);
            }
        } else {
            diagnosedMissingModule_ = false;
            if (!diagnosedMissingSignature_) {
                diagnosedMissingSignature_ = true;
                logger().warn("Bedrock 1.26.52 ClientInstanceUpdate unresolved; no game-thread "
                              "driver means no player position or acoustic updates "
                              "(PT_LOAD={}, readable={}, exec={}, scanned={} KiB, "
                              "execScanned={} KiB, partialExec={}, patternBytes={}, "
                              "ambiguity={}, BlockSolid=0x{:x})",
                              report.segments, report.readableSegments,
                              report.executableSegments, report.bytesScanned / 1024,
                              report.bytesExecutable / 1024,
                              report.partiallyMappedExecSegments, report.patternBytes,
                              updateMatch.hits, solidAddress);
                if (report.executableSegments > 0 && report.bytesExecutable < 64 * 1024)
                    logger().warn("hook scan reached only {} KiB of {} executable segment(s); "
                                  "the signature scanner may not be covering the full game library",
                                  report.bytesExecutable / 1024, report.executableSegments);
            }
        }
        return false;
    }
    diagnosedMissingModule_ = false;
    diagnosedMissingSignature_ = false;
    announcedScanPossible_ = true;

    void* original = nullptr;
    const int rc = sprbedrock::memory::hook(reinterpret_cast<void*>(updateAddress),
                                    reinterpret_cast<void*>(&clientUpdateDetour),
                                    &original);
    if (rc != 0 || !original) {
        logger().error("ClientInstanceUpdate hook refused (rc={})", rc);
        return false;
    }

    // The world query is attached separately. Losing it costs occlusion and the room
    // measurement; everything that only needs a position - FMOD listener, reverb and
    // echo sends, per-source rendering - keeps working. That is a far better failure
    // mode than "no audio features at all", and this is the exact state the device has
    // been stuck in.
    if (solidAddress != 0) {
        g_solidFunction.store(reinterpret_cast<SolidFn>(solidAddress),
                              std::memory_order_release);
        logger().info("world block query attached at 0x{:x}", solidAddress);
    } else {
        g_solidFunction.store(nullptr, std::memory_order_release);
        // Log once per state change, naming what is lost and what is not.
        static bool warnedNoWorldQuery = false;
        if (!warnedNoWorldQuery) {
            warnedNoWorldQuery = true;
            const auto report = sprbedrock::memory::scanDiagnostics(
                kBlockSolidPattern, "libminecraftpe.so");
            logger().warn("world block query unresolved (BlockSolid=0x0, patternBytes={}, "
                          "execScanned={} KiB). Consequence: occlusion and the room "
                          "measurement are inactive; positions, reverb sends and "
                          "per-source rendering are unaffected. The frame hook itself is "
                          "installed, which it was not before this fix.",
                          report.patternBytes, report.bytesExecutable / 1024);
        }
    }

    g_originalUpdate.store(reinterpret_cast<ClientUpdateFn>(original),
                           std::memory_order_release);
    g_updateTarget.store(reinterpret_cast<void*>(updateAddress), std::memory_order_release);
    hookInstalled_.store(true, std::memory_order_release);
    logger().info("Bedrock 1.26.52 frame/world hooks attached");
    if (audio::FmodSourceTap::install()) {
        logger().info("FMOD source taps attached; OpenAL Soft EFX master bridge will start after FMOD system initialization");
    } else {
        g_fmodTapFailureLogged.store(true, std::memory_order_release);
        logger().warn("FMOD source tap not attached yet; original game audio is untouched");
    }
    return true;
}

void BedrockRuntime::removeHook() noexcept {
    if (!hookInstalled_.exchange(false, std::memory_order_acq_rel)) return;
    const void* target = g_updateTarget.exchange(nullptr, std::memory_order_acq_rel);
    if (target) {
        sprbedrock::memory::unhook(const_cast<void*>(target),
                           reinterpret_cast<void*>(&clientUpdateDetour));
    }
    g_originalUpdate.store(nullptr, std::memory_order_release);
    g_solidFunction.store(nullptr, std::memory_order_release);
    logger().info("Bedrock update hook detached");
}

void BedrockRuntime::onClientUpdate(void* client) noexcept {
    if (!enabled_.load(std::memory_order_acquire) || !client) return;
    clientInstance_.store(client, std::memory_order_release);
    const std::uint64_t frame = frames_.fetch_add(1, std::memory_order_relaxed) + 1;

    // FMOD may be loaded a little after the game library; retry on the game
    // thread until its exported wrappers are available.
    if (!audio::FmodSourceTap::installed() && (frame % 60U) == 0U) {
        if (audio::FmodSourceTap::install()) {
            logger().info("FMOD source taps attached (playSound, source 3D, listener 3D); effects route pending");
        }
    }
    if (audio::FmodSourceTap::installed() && (frame % 300U) == 0U) {
        const auto counts = audio::FmodSourceTap::snapshot();
        static std::uint64_t shownPlay = 0, shownSources = 0, shownListeners = 0;
        if (counts.playSoundCalls != shownPlay || counts.positionedSources != shownSources ||
            counts.listenerUpdates != shownListeners) {
            logger().info("FMOD tap observed: playSound={}, source3D={}, listener3D={}, last=({:.2f},{:.2f},{:.2f})",
                          counts.playSoundCalls, counts.positionedSources,
                          counts.listenerUpdates, counts.sourceX, counts.sourceY,
                          counts.sourceZ);
            shownPlay = counts.playSoundCalls;
            shownSources = counts.positionedSources;
            shownListeners = counts.listenerUpdates;
        }
        static std::uint64_t shownUi = 0, shownWorld3D = 0, shownUnknownMode = 0;
        if (counts.uiSoundCalls != shownUi ||
            counts.explicit3DWorldCandidates != shownWorld3D ||
            counts.unknownModeCalls != shownUnknownMode) {
            logger().info("FMOD EFX source census: explicit3D={}, UI-excluded={}, unknownMode={}, lastMode=0x{:x}, getMode={}, getName={}",
                          counts.explicit3DWorldCandidates, counts.uiSoundCalls,
                          counts.unknownModeCalls, counts.lastChannelMode,
                          counts.modeQueryAvailable, counts.soundNameQueryAvailable);
            shownUi = counts.uiSoundCalls;
            shownWorld3D = counts.explicit3DWorldCandidates;
            shownUnknownMode = counts.unknownModeCalls;
        }
        const auto occlusion = audio::FmodSourceOcclusion::status();
        static std::uint32_t shownOcclusionSources = 0;
        static bool showedOcclusionProcessing = false;
        if (occlusion.attachedSources != shownOcclusionSources ||
            (!showedOcclusionProcessing && occlusion.processedBlocks > 0)) {
            logger().info("FMOD source occlusion DSP: sources={}, processed={}, worldEvaluations={}",
                          occlusion.attachedSources, occlusion.processedBlocks,
                          occlusion.evaluatedSources);
            shownOcclusionSources = occlusion.attachedSources;
            showedOcclusionProcessing = occlusion.processedBlocks > 0;
        }
    }

    void* player = virtualCall0(client, kClientInstanceGetLocalPlayerSlot);
    void* region = virtualCall0(client, kClientInstanceGetRegionSlot);
    player_.store(player, std::memory_order_release);

    spr::Vec3 position{};
    bool havePosition = false;
    void* component = nullptr;
    GamePosition raw{};
    const bool readOk = player && safeField(player, kActorStateVectorComponentOffset, component) &&
                        component && safeRead(component, &raw, sizeof(raw));
    const bool valuesOk = readOk && std::isfinite(raw.x) && std::isfinite(raw.y) &&
                          std::isfinite(raw.z) && std::abs(raw.x) < kWorldLimit &&
                          std::abs(raw.y) < kWorldLimit && std::abs(raw.z) < kWorldLimit;
    if (valuesOk) {
        position = {raw.x, raw.y + kEyeHeight, raw.z};
        havePosition = true;
    }

    // This gate blocked the entire acoustic chain for a whole session and said
    // nothing. Everything downstream - measurement, per-source rendering, occlusion -
    // is conditional on havePosition, so when it is false the mod looks like it is
    // running (the master DSP still processes the mix) while producing no acoustics at
    // all. Name the exact failing step, once per state, so the next log is actionable.
    if (!havePosition) {
        static int reportedPositionFailure = -1;
        const int reason = !player ? 0 : (!component ? 1 : (!readOk ? 2 : (!valuesOk ? 3 : -1)));
        if (reason >= 0 && reason != reportedPositionFailure) {
            reportedPositionFailure = reason;
            const char* what = reason == 0   ? "local player pointer is null (vtable slot 32 "
                                               "did not return a player)"
                               : reason == 1 ? "state vector component is null (offset 0x208 "
                                               "did not yield a component)"
                               : reason == 2 ? "state vector component is not readable"
                                             : "state vector held non-finite or out-of-range "
                                               "values";
            logger().warn("listener position unavailable: {}. Player position, room "
                          "measurement, per-source rendering and occlusion all stay "
                          "inactive until this resolves (client={}, player={})",
                          what, client != nullptr, player != nullptr);
        }
    }

    const void* priorRegion = region_.exchange(region, std::memory_order_acq_rel);
    if (region && region != priorRegion) {
        world_.bind(region, g_solidFunction.load(std::memory_order_acquire),
                    std::this_thread::get_id(), 0.5f);
    } else if (!region && priorRegion) {
        world_.clear();
    }
    // The listener position has TWO independent sources, and until now only the
    // fragile one was used.
    //
    //   * the game object: vtable slot 32 -> player -> +0x208. Version-specific, and
    //     on the device it produced nothing at all - which is why the room was never
    //     measured (acousticUpdates = 0) and the effects ran un-driven.
    //   * FMOD: System::set3DListenerAttributes, which we already detour. On the same
    //     session it reported listenerUpdates = 17303. The game computes the listener
    //     position every frame and hands it to FMOD, so this is the SAME value, from
    //     the same engine, through a path that does not depend on a hardcoded offset.
    //
    // Using the FMOD reading as a fallback is not a workaround: it is the more
    // trustworthy of the two, because it is the value the audio system itself acts on.
    bool listenerFromFmod = false;
    if (!havePosition && player && region && audio::FmodSourceTap::installed()) {
        const auto tap = audio::FmodSourceTap::snapshot();
        if (tap.listenerUpdates > 0) {
            const spr::Vec3 candidate{tap.listenerX, tap.listenerY, tap.listenerZ};
            // Same sanity test as the game-object path: a live listener is finite and
            // inside the world. A zero update count means FMOD has never been told,
            // so an all-zero vector is not evidence of anything either.
            const bool plausible =
                std::isfinite(candidate.x) && std::isfinite(candidate.y) &&
                std::isfinite(candidate.z) &&
                std::abs(candidate.x) < kWorldLimit && std::abs(candidate.y) < kWorldLimit &&
                std::abs(candidate.z) < kWorldLimit &&
                (candidate.x != 0.0 || candidate.y != 0.0 || candidate.z != 0.0);
            if (plausible) {
                position = candidate;
                havePosition = true;
                listenerFromFmod = true;
                static bool announcedFmodListener = false;
                if (!announcedFmodListener) {
                    announcedFmodListener = true;
                    logger().info("listener position from FMOD ({:.2f}, {:.2f}, {:.2f}) after "
                                  "{} update(s); the game-object read is unavailable, so this "
                                  "is the path the acoustics use",
                                  position.x, position.y, position.z,
                                  static_cast<unsigned long long>(tap.listenerUpdates));
                }
            }
        }
    }

    if (havePosition) {
        listenerX_.store(position.x, std::memory_order_relaxed);
        listenerY_.store(position.y, std::memory_order_relaxed);
        listenerZ_.store(position.z, std::memory_order_relaxed);
    }

    // The region is only needed for raycasting, and it comes from a separate vtable
    // slot. Losing it must not silently disable the listener as well: the two were
    // ANDed together, so a missing region also stopped the room being measured for a
    // player whose position was perfectly well known.
    const bool haveRegion = (region != nullptr) || world_.available();
    const bool worldAvailable = world_.available();
    const bool solidQueryAvailable =
        g_solidFunction.load(std::memory_order_acquire) != nullptr;
    haveListener_.store(havePosition && haveRegion, std::memory_order_release);

    // Emit a state-change line immediately and a heartbeat every 600 frames. This
    // distinguishes a missing game-thread driver from a failed world/listener input.
    const int positionSource = !havePosition ? 0 : (listenerFromFmod ? 2 : 1);
    static int lastPositionSource = -1;
    static bool lastWorldAvailable = false;
    static bool lastRegionPresent = false;
    static bool lastSolidQueryAvailable = false;
    static bool inputStateLogged = false;
    const bool inputStateChanged = !inputStateLogged ||
        positionSource != lastPositionSource || worldAvailable != lastWorldAvailable ||
        (region != nullptr) != lastRegionPresent ||
        solidQueryAvailable != lastSolidQueryAvailable;
    if (inputStateChanged || (frame % 600U) == 0U) {
        const auto tap = audio::FmodSourceTap::snapshot();
        const char* sourceName = positionSource == 2 ? "FMOD listener fallback" :
                                 positionSource == 1 ? "game player component" : "none";
        logger().info("SPRZ acoustic inputs: frame={}, client={}, player={}, component={}, "
                      "regionPresent={}, solidQuery={}, worldAvailable={}, "
                      "positionSource='{}', gameReadOk={}, gameValuesOk={}, "
                      "usedPos=({:.2f},{:.2f},{:.2f}), haveListener={}, "
                      "FMOD listener=({:.2f},{:.2f},{:.2f}), listenerUpdates={}",
                      static_cast<unsigned long long>(frame), client != nullptr,
                      player != nullptr, component != nullptr, region != nullptr,
                      solidQueryAvailable, worldAvailable, sourceName, readOk, valuesOk,
                      position.x, position.y, position.z, havePosition && haveRegion,
                      tap.listenerX, tap.listenerY, tap.listenerZ,
                      static_cast<unsigned long long>(tap.listenerUpdates));
        lastPositionSource = positionSource;
        lastWorldAvailable = worldAvailable;
        lastRegionPresent = region != nullptr;
        lastSolidQueryAvailable = solidQueryAvailable;
        inputStateLogged = true;
    }
    if (!havePosition || !worldAvailable) {
        const int reason = !havePosition ? 1 : (!region ? 2 : (!solidQueryAvailable ? 3 : 4));
        static int lastSkipReason = -1;
        if (reason != lastSkipReason) {
            const char* what = reason == 1 ? "no valid listener position" :
                               reason == 2 ? "no world region" :
                               reason == 3 ? "world solid-query unresolved" :
                                             "world adapter unavailable";
            logger().warn("SPRZ acoustic evaluation prerequisites missing: {}; "
                          "havePosition={}, regionPresent={}, solidQuery={}, worldAvailable={}",
                          what, havePosition, region != nullptr, solidQueryAvailable,
                          worldAvailable);
            lastSkipReason = reason;
        }
    }

    // The listener has to be where the player is before anything measures the room,
    // otherwise occlusion and the reverb are computed for the world origin.
    if (audio::FmodSourceTap::installed()) {
        void* system = audio::FmodSourceTap::latestSystem();
        void* channel = audio::FmodSourceTap::latestChannel();
        if (system != nullptr) {
            if (havePosition) {
                audio::FmodSourceOcclusion::setListenerPosition(position);
            }
            // Adopt the newest channel as soon as it appears, not only on the next
            // occlusion tick: a one-shot sound can finish inside five frames.
            audio::FmodSourceOcclusion::adoptChannel(system, channel);
        }
    }
    if (audio::FmodSourceTap::installed() && (frame % 5U) == 0U) {
        const auto config = FeatureState::instance().applyTo(spr::SoundPhysicsConfig{});
        audio::FmodSourceOcclusion::update(world_, config);
    }
    const auto measurementNow = std::chrono::steady_clock::now();
    const bool inputsValid = havePosition && world_.available();
    if (!inputsValid || region != priorRegion) {
        // Stop NEW wet input on teardown/transition; preserve existing EFX tails.
        spr::AcousticResult silence{};
        audio::FmodMasterEfxBridge::publishAcoustics(silence);
    }
    if (measurementNow >= nextMeasurement_ || region != priorRegion) {
        nextMeasurement_ = measurementNow + std::chrono::milliseconds(500);
        const auto features = FeatureState::instance().get();
        float environmentWet = 0.35f;
        spr::RaycastMeasurement roomMeasurement;
        bool haveRoomMeasurement = false;
        bool openTerrain = false;
        spr::SppRoomMeasurement sppRoom;
        if (havePosition && world_.available()) {
            spr::RaycastSettings raySettings;
            raySettings.rayCount = 24;
            raySettings.maxDistance = 48.0f;
            roomMeasurement = spr::measureEnvironment(world_, position, raySettings);
            haveRoomMeasurement = spr::probeIsSane(roomMeasurement.probe);
            sppRoom = spr::measureSppRoom(world_, position, roomMeasurement);
            // Extended upward probes veto a short-range false sky classification.
            if (sppRoom.roofDetected) roomMeasurement.probe.openSky = 0.0f;
            openTerrain = haveRoomMeasurement && spr::isOpenTerrain(roomMeasurement.probe);
        }
        if (havePosition && world_.available()) {
            auto config = FeatureState::instance().applyTo(spr::SoundPhysicsConfig{});
            config.environmentEvaluationRayCount = 16;
            config.environmentEvaluationRayBounces = 2;
            config.evaluateAmbientSounds = true;
            spr::SoundInput input;
            input.source = position + spr::Vec3{0.75, 0.0, 0.0};
            input.listener = position;
            input.ambient = true;
            input.sourceMaxDistance = 64.0f;
            const auto environment = spr::AcousticEvaluator::evaluate(world_, config, input);
            if (!environment.evaluated) {
                audio::FmodMasterEfxBridge::publishAcoustics(spr::AcousticResult{});
                static bool warnedNoEvaluation = false;
                if (!warnedNoEvaluation) {
                    warnedNoEvaluation = true;
                    logger().warn("SPRZ sends never start: the environment is not evaluated "
                                  "(worldAvailable={}, havePosition={}). No acoustics are "
                                  "published, so the room stays at its zero default.",
                                  world_.available(), havePosition);
                }
            }
            if (environment.evaluated) {
                spr::AcousticResult gated = environment;
                // Bounded SPP-derived listener return visibility shapes the existing
                // SPR bands; no replacement of source occlusion, Doppler or backend.
                if (sppRoom.valid) {
                    const float earlyMix = 0.75f + 0.25f * sppRoom.earlyVisibility;
                    const float lateMix = 0.75f + 0.25f * sppRoom.lateVisibility;
                    for (std::size_t band = 0; band < gated.sendGain.size(); ++band)
                        gated.sendGain[band] *= band < 2 ? earlyMix : lateMix;
                }
                if (openTerrain) {
                    // Open terrain stops new wet input only. The worker ramps the sends
                    // down, while the existing EFX reverb state is left untouched so
                    // its accumulated tail can decay naturally.
                    gated.sendGain.fill(0.0f);
                    gated.echoSendGain = 0.0f;
                    gated.echoEnergy = 0.0f;
                    gated.echoFeedback = 0.0f;
                }
                const float rawSend = *std::max_element(environment.sendGain.begin(),
                                                        environment.sendGain.end());
                // Keep the return blend at its last enclosed-room value while in open
                // terrain. Only the input sends go dry, allowing the existing tail to
                // keep rendering at its normal level until it decays away.
                static float lastEnclosedWet = 0.35f;
                if (!openTerrain)
                    lastEnclosedWet = std::clamp(0.10f + rawSend * 0.70f, 0.10f, 0.80f);
                environmentWet = lastEnclosedWet;
                // Publish the whole measurement, not just the wet scalar. The open-
                // terrain gate removes new reverb/echo input without muting the effect
                // return, so previously generated reverb remains audible as it decays.
                audio::FmodMasterEfxBridge::publishAcoustics(gated);
                // counts make the log self-diagnosing: worldAvailable says whether the
                // raycast could run at all, environmentRayCount and blockHitCount say
                // whether it found anything. A zero hit count with a zero room means
                // "this spot really is open"; a zero ray count means the measurement
                // never happened, which is a bug, not physics.
                static std::uint32_t shownRays = 0xffffffffu;
                static std::uint32_t shownHits = 0xffffffffu;
                if (environment.environmentRayCount != shownRays ||
                    environment.blockHitCount != shownHits) {
                    shownRays = environment.environmentRayCount;
                    shownHits = environment.blockHitCount;
                    logger().info("SPRZ environment measurement: rays={}, blockHits={}, "
                                  "sharedAirspace={}, worldAvailable={}",
                                  environment.environmentRayCount, environment.blockHitCount,
                                  environment.sharedAirspaceCount, world_.available());
                }
                logger().info("SPRZ room at listener: openTerrain={} openSky={:.2f} enclosure={:.2f} "
                              "send=({:.3f} {:.3f} {:.3f} {:.3f}) "
                              "echoEnergy={:.3f} wet={:.3f}",
                              openTerrain, haveRoomMeasurement ? roomMeasurement.probe.openSky : -1.0f,
                              haveRoomMeasurement ? roomMeasurement.probe.enclosure : -1.0f,
                              gated.sendGain[0], gated.sendGain[1], gated.sendGain[2],
                              gated.sendGain[3], gated.echoEnergy, environmentWet);
            }
        }
        // Shape only enclosed rooms. On cave exit, preserve the last room's decay
        // parameters while sends ramp to zero; rewriting decay to the outdoor minimum
        // would cut off the reverb tail we are explicitly trying to preserve.
        if (haveRoomMeasurement) {
            const float originalDecay = spr::sabineDecaySeconds(roomMeasurement.probe);
            const float decay = sppRoom.valid
                ? 0.75f * originalDecay + 0.25f * sppRoom.decaySeconds
                : originalDecay;
            const float size = spr::characteristicSizeFor(roomMeasurement.probe);
            const float density = spr::densityForSize(size);
            const float gainHF = std::clamp(
                1.15f - 1.30f * roomMeasurement.probe.meanAbsorption, 0.25f, 1.0f);
            if (!openTerrain && decay > 0.0f)
                audio::FmodMasterEfxBridge::publishRoomShape(decay, density, gainHF);
            static std::uint32_t shownRays = 0xffffffffu;
            static float shownDecay = -1.0f;
            if (roomMeasurement.raysHit != shownRays ||
                std::abs(decay - shownDecay) > 0.05f) {
                shownRays = roomMeasurement.raysHit;
                shownDecay = decay;
                logger().info("SPRZ room measurement: rays={}/{}, meanDist={:.2f}m, "
                              "enclosure={:.2f}, openSky={:.2f}, openTerrain={}, "
                              "reflectivity={:.2f}, absorption={:.2f} -> decay={:.2f}s density={:.3f}",
                              roomMeasurement.raysHit, roomMeasurement.raysCast,
                              roomMeasurement.meanHitDistance, roomMeasurement.probe.enclosure,
                              roomMeasurement.probe.openSky, openTerrain,
                              roomMeasurement.meanReflectivity,
                              roomMeasurement.probe.meanAbsorption, decay, density);
            }
        }

        audio::FmodMasterEfxBridge::tick(audio::FmodSourceTap::latestSystem(),
                                         features.reverb, features.echo, environmentWet);
        const auto efx = audio::FmodMasterEfxBridge::status();
        // First successful attach and every later state flip are the moments worth a
        // full table, so a report does not depend on the user thinking to ask.
        static bool dumpedEfxState = false;
        if (efx.dspAttached && !dumpedEfxState) {
            dumpedEfxState = true;
            sprz::diag::dumpState("EFX master DSP attached");
        }
        static bool shownPerSource = false;
        if (efx.perSourceEnabled && !shownPerSource) {
            shownPerSource = true;
            const auto taps = audio::FmodChannelTap::status();
            logger().info("per-source EFX: enabled, live={}, rendered={}, dropped={}, taps={}",
                          efx.perSourceLive,
                          static_cast<unsigned long long>(efx.perSourceRendered),
                          static_cast<unsigned long long>(efx.perSourceDropped), taps.activeTaps);
        }
        static bool shownEfxAttached = false;
        if (efx.dspAttached != shownEfxAttached) {
            logger().info("OpenAL Soft EFX master DSP {} (rate={} Hz, processed={}, dryOnly={}, queueDrops={})",
                          efx.dspAttached ? "attached" : "detached", efx.sampleRate,
                          efx.processedBlocks, efx.dryOnlyBlocks, efx.queueOverruns);
            shownEfxAttached = efx.dspAttached;
        }
    }
}

RuntimeState BedrockRuntime::state() const noexcept {
    RuntimeState s;
    s.hookInstalled = hookInstalled_.load(std::memory_order_acquire);
    s.worldAvailable = world_.available();
    s.haveListener = haveListener_.load(std::memory_order_acquire);
    s.listener = {listenerX_.load(std::memory_order_relaxed),
                  listenerY_.load(std::memory_order_relaxed),
                  listenerZ_.load(std::memory_order_relaxed)};
    s.frames = frames_.load(std::memory_order_relaxed);
    return s;
}

} // namespace sprbedrock::bedrock
