#include "launcher/LauncherMenu.hpp"

#include "launcher/MenuAbi.hpp"

#include <dlfcn.h>
#include <time.h>

#include <cstdint>

#include <array>
#include <cstring>
#include <string>
#include <set>

#include "bedrock/FeatureState.hpp"
#include "spzr/Log.hpp"
#if defined(SPZR_NEWER_SUPPORT)
#include "spzr/Version.hpp"
#endif

namespace spzr::launcher {
namespace {

using RegisterFn = bool (*)(const abi::ModuleInfo&);
using UnregisterFn = void (*)(std::string_view);

// The launcher exports these from the preloader it loads into the process. They
// are resolved at run time instead of being left as undefined symbols so the mod
// still loads (and still logs) on a launcher build that predates the mod menu.
RegisterFn g_register = nullptr;
UnregisterFn g_unregister = nullptr;
bool g_resolved = false;
bool g_resolvedOk = false;
std::uint64_t g_nextRetryNs = 0;

std::uint64_t nowNs() noexcept {
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return static_cast<std::uint64_t>(now.tv_sec) * 1'000'000'000ULL +
           static_cast<std::uint64_t>(now.tv_nsec);
}

constexpr const char* kPreloaderSoname = "libpreloader.so";
// Itanium-mangled names. The strings used before this fix were MALFORMED, and that is
// the entire reason the Mod Menu cards never appeared: the launcher logged
// "registerModule not exported" forever while the symbol was present under a different
// spelling. Two independent mistakes:
//   * `ModuleInfo` is TEN characters, so the mangled length prefix must be 10, not 6.
//   * unregisterModule takes libc++'s std::string_view (the NDK stdlib), mangled with
//     the __ndk1 abi tag, not the libstdc++ NSt* form.
// Verified by compiling a TU that calls both against the SDK headers and reading the
// undefined symbols out of the object with llvm-nm.
constexpr const char* kRegisterMangled =
    "_ZN2pl7modmenu14registerModuleERKNS0_10ModuleInfoE";
constexpr const char* kUnregisterMangled =
    "_ZN2pl7modmenu16unregisterModuleENSt6__ndk117basic_string_viewIcNS1_11char_traitsIcEEEE";
// Tried in order before giving up. A different libc++ abi tag produces a different
// mangling for unregisterModule, and resolving either spelling beats refusing to
// register at all.
constexpr const char* kRegisterAlternatives[] = {
    "_ZN2pl7modmenu14registerModuleERKNS0_10ModuleInfoE",
};
constexpr const char* kUnregisterAlternatives[] = {
    "_ZN2pl7modmenu16unregisterModuleENSt6__ndk117basic_string_viewIcNS1_11char_traitsIcEEEE",
    "_ZN2pl7modmenu16unregisterModuleESt17basic_string_viewIcSt11char_traitsIcEE",
};

// The preloader may not be resident the instant the mod loads, and a failed
// dlopen must not be remembered: 0.1.4.3 registered its cards successfully, so
// "not exported" here is far more likely to be "asked too early" than a genuinely
// missing symbol. A failed attempt re-arms a one-second retry instead of giving up
// for the lifetime of the process.
void resolveSymbols() noexcept {
    if (g_resolved) return;

    void* handle = dlopen(kPreloaderSoname, RTLD_NOW | RTLD_NOLOAD);
    if (handle == nullptr) handle = dlopen(kPreloaderSoname, RTLD_NOW);
    if (handle == nullptr) {
        SPZR_LOGW("launcher menu: {} not loadable yet ({}); will retry",
                  kPreloaderSoname, dlerror() ? dlerror() : "unknown");
        g_nextRetryNs = nowNs() + 1'000'000'000ULL;
        return;
    }

    g_register = nullptr;
    g_unregister = nullptr;
    for (const char* candidate : kRegisterAlternatives) {
        g_register = reinterpret_cast<RegisterFn>(dlsym(handle, candidate));
        if (g_register != nullptr) break;
    }
    for (const char* candidate : kUnregisterAlternatives) {
        g_unregister = reinterpret_cast<UnregisterFn>(dlsym(handle, candidate));
        if (g_unregister != nullptr) break;
    }
    if (g_register == nullptr) {
        // Retried every second; warn once so a launcher build without the export does
        // not fill the log at 5 Hz.
        static bool g_retryWarned = false;
        if (!g_retryWarned) {
            g_retryWarned = true;
            // Name the exact spelling that was tried: a mangling mismatch and a
            // genuinely missing export are identical in a log otherwise, and that
            // ambiguity is what let this bug survive four releases.
            SPZR_LOGW("launcher menu: {} loaded but registerModule not found as {}; "
                      "will retry", kPreloaderSoname, kRegisterMangled);
        }
        g_nextRetryNs = nowNs() + 1'000'000'000ULL;
        return;
    }
    g_resolvedOk = true;
    g_resolved = true;
    g_nextRetryNs = 0;
    SPZR_LOGI("launcher menu: registerModule resolved at {}",
              reinterpret_cast<void*>(g_register));
}

// Cards that the launcher accepted. Persisting this across retries is what stops the
// retry loop from re-registering and re-rejecting the same module ids.
std::set<std::string> g_registeredIds;
bool g_cardsDone = false;

bool retryReady() noexcept {
    if (g_resolved) return true;
    if (g_nextRetryNs == 0) return true;
    return nowNs() >= g_nextRetryNs;
}

bool parseBool(std::string_view text) noexcept {
    if (text == "1") return true;
    auto eqIgnoreCase = [](std::string_view a, std::string_view b) noexcept {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            char ca = a[i];
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
            if (ca != b[i]) return false;
        }
        return true;
    };
    return eqIgnoreCase(text, "true") || eqIgnoreCase(text, "on") ||
           eqIgnoreCase(text, "yes");
}

abi::ConfigEntry toggleEntry(std::string key, std::string displayName) {
    abi::ConfigEntry e;
    e.key = std::move(key);
    e.displayName = std::move(displayName);
    e.type = abi::ConfigType::Toggle;
    e.defaultValue = "true";
    return e;
}

// One card, described without any ABI types so the table stays readable.
struct CardSpec {
    const char* id;
    const char* title;
    const char* description;
    bool defaultEnabled;
    bool hasLowpassToggle;            // occlusion only: extra config entry
    void (*apply)(bool on);           // toggle sink
    void (*applyKey)(std::string_view key, bool on); // config sink (may be null)
};

#if defined(SPZR_NEWER_SUPPORT)
constexpr const char* kReverbId = "spzr_ns.reverb";
constexpr const char* kEchoId = "spzr_ns.echo";
constexpr const char* kOcclusionId = "spzr_ns.occlusion";
constexpr const char* kOcclusionVolumeId = "spzr_ns.occlusion_volume";
constexpr const char* kDopplerId = "spzr_ns.doppler";
#else
constexpr const char* kReverbId = "spzr.reverb";
constexpr const char* kEchoId = "spzr.echo";
constexpr const char* kOcclusionId = "spzr.occlusion";
constexpr const char* kOcclusionVolumeId = "spzr.occlusion_volume";
constexpr const char* kDopplerId = "spzr.doppler";
constexpr const char* kWaterDrowningId = "spzr.water_drowning";
#endif

void applyReverb(bool on) {
    sprbedrock::bedrock::FeatureState::instance().setReverb(on);
    SPZR_LOGI("feature toggle: {} = {}", kReverbId, on);
}
void applyEcho(bool on) {
    sprbedrock::bedrock::FeatureState::instance().setEcho(on);
    SPZR_LOGI("feature toggle: {} = {}", kEchoId, on);
}
void applyOcclusion(bool on) {
    sprbedrock::bedrock::FeatureState::instance().setOcclusion(on);
    SPZR_LOGI("feature toggle: {} = {}", kOcclusionId, on);
}
void applyOcclusionVolume(bool on) {
    sprbedrock::bedrock::FeatureState::instance().setOcclusionVolume(on);
    SPZR_LOGI("feature toggle: {} = {}", kOcclusionVolumeId, on);
}
void applyDoppler(bool on) {
    sprbedrock::bedrock::FeatureState::instance().setDoppler(on);
    SPZR_LOGI("feature toggle: {} = {}", kDopplerId, on);
}
#if !defined(SPZR_NEWER_SUPPORT)
void applyWaterDrowning(bool on) {
    sprbedrock::bedrock::FeatureState::instance().setWaterDrowning(on);
    SPZR_LOGI("feature toggle: {} = {}", kWaterDrowningId, on);
}
#endif

void applyOcclusionConfig(std::string_view key, bool on) {
    auto& state = sprbedrock::bedrock::FeatureState::instance();
    if (key == "soundOcclusion") {
        state.setSoundOcclusion(on);
        SPZR_LOGI("feature toggle: {}.soundOcclusion = {}", kOcclusionId, on);
    } else if (key == "occlusionLowpass") {
        state.setOcclusionLowpass(on);
        SPZR_LOGI("feature toggle: {}.occlusionLowpass = {}", kOcclusionId, on);
    }
}

#if defined(SPZR_NEWER_SUPPORT)
constexpr std::array<CardSpec, 5> kCards{{
    {kReverbId, "Reverb", "SPR room reverb feature toggle.", true, false,
     &applyReverb, nullptr},
    {kEchoId, "Echo", "SPR reflected-echo feature toggle.", true, false,
     &applyEcho, nullptr},
    {kOcclusionId, "Occlusion",
     "Controls obstruction attenuation and low-pass wall muffling. "
     "Occlusion Volume is a separate effect module.",
     true, true, &applyOcclusion, &applyOcclusionConfig},
    {kOcclusionVolumeId, "Occlusion Volume",
     "EFX: scales down direct loudness for 3D sounds behind walls and obstacles. "
     "Clear-path and UI sounds stay untouched.",
     true, false, &applyOcclusionVolume, nullptr},
    {kDopplerId, "Doppler Effect",
     "Physical 3D Doppler pitch shift for moving sounds and player movement.", true,
     false, &applyDoppler, nullptr},
}};
#else
constexpr std::array<CardSpec, 6> kCards{{
    {kReverbId, "Reverb", "SPR room reverb feature toggle.", true, false,
     &applyReverb, nullptr},
    {kEchoId, "Echo", "SPR reflected-echo feature toggle.", true, false,
     &applyEcho, nullptr},
    {kOcclusionId, "Occlusion",
     "Controls obstruction attenuation and low-pass wall muffling. "
     "Occlusion Volume is a separate effect module.",
     true, true, &applyOcclusion, &applyOcclusionConfig},
    {kOcclusionVolumeId, "Occlusion Volume",
     "EFX: scales down direct loudness for 3D sounds behind walls and obstacles. "
     "Clear-path and UI sounds stay untouched.",
     true, false, &applyOcclusionVolume, nullptr},
    {kDopplerId, "Doppler Effect",
     "Physical 3D Doppler pitch shift for moving sounds and player movement.", true,
     false, &applyDoppler, nullptr},
    {kWaterDrowningId, "Water Drowning Effect",
     "Muffles and lowers sound like real life when submerged underwater, with "
     "near-zero reverb from dense water. Menus and UI sounds stay untouched.",
     true, false, &applyWaterDrowning, nullptr},
}};
#endif

#if defined(SPZR_NEWER_SUPPORT)
std::string& runtimeModIdStorage() {
    static std::string id(spzr::version::Name);
    return id;
}
const char* activeModId() noexcept {
    const std::string& id = runtimeModIdStorage();
    return id.empty() ? "SPZR Newer Support" : id.c_str();
}
#else
constexpr const char* kModId = "Sound Physic Zero Remastered";
constexpr const char* activeModId() noexcept { return kModId; }
#endif

abi::ModuleInfo buildCard(const CardSpec& spec) {
    abi::ModuleInfo info;
    info.moduleId = spec.id;
    info.displayName = spec.title;
    info.description = spec.description;
    info.modId = activeModId();
    info.defaultEnabled = spec.defaultEnabled;
    info.hideInHudEditor = false;

    if (spec.hasLowpassToggle) {
        info.configs.push_back(toggleEntry("soundOcclusion", "Sound Occlusion"));
        info.configs.push_back(toggleEntry("occlusionLowpass", "Occlusion Lowpass"));
    }

    info.onToggle = [apply = spec.apply](std::string_view, bool on) {
        if (apply != nullptr) apply(on);
    };
    if (spec.applyKey != nullptr) {
        info.onConfigChanged = [applyKey = spec.applyKey](
                                   std::string_view, std::string_view key, std::string_view value) {
            applyKey(key, parseBool(value));
        };
    }
    // The launcher dereferences this slot unconditionally for cards that carry
    // keybinds; it must never be an empty std::function. None of our cards bind a
    // key today, so this is an explicit no-op rather than a default-constructed
    // (and therefore throwing on call) callback.
    info.onKeybind = abi::OnKeybind([](std::string_view, std::string_view, bool) noexcept {});
    return info;
}

} // namespace

bool registerLauncherMenu() noexcept {
    // Once every card is in, stop talking to the launcher entirely.
    if (g_cardsDone) return true;
    if (!g_resolvedOk && !retryReady()) return false;
    resolveSymbols();
    if (!g_resolvedOk) return false;

    bool all = true;
    int succeeded = 0;
    for (const CardSpec& spec : kCards) {
        // Each card is constructed, registered and then destroyed inside this
        // scope; the launcher copies what it keeps.
        const abi::ModuleInfo info = buildCard(spec);
        const bool ok = g_register(info);
        SPZR_LOGI("launcher menu card '{}' registered: {}", spec.id, ok);
        if (!ok) {
            // The preloader logs its own rejection reason (missing field, bad config
            // type, duplicate id) but at its log level, which the device may not show.
            // Repeat the essentials here so the SPZR log line alone is actionable.
            SPZR_LOGW("launcher menu card '{}' rejected by preloader: modId='{}' "
                      "configs={} defaultEnabled={} descriptionLen={}", spec.id, activeModId(),
                      static_cast<int>(buildCard(spec).configs.size()),
                      spec.defaultEnabled, static_cast<int>(std::strlen(spec.description)));
        }
        // A card that registered before must never be registered again: the preloader
        // rejects a module_id it already holds ("Rejected duplicate Mod Menu module")
        // and returns false. The caller retries this function up to 25 times, so
        // re-sending a successful card turned its own success into a reported failure
        // on every later attempt.
        if (ok) {
            g_registeredIds.insert(spec.id);
            ++succeeded;
        } else if (g_registeredIds.count(spec.id) != 0) {
            // Already ours; the launcher simply refused the duplicate. Not a failure.
            ++succeeded;
        } else {
            all = false;
        }
    }
    if (all) g_cardsDone = true;
    if (!all)
        SPZR_LOGW("launcher menu: {} of {} SPZR cards were rejected", 
                  static_cast<int>(kCards.size()) - succeeded,
                  static_cast<int>(kCards.size()));
    return all;
}

void unregisterLauncherMenu() noexcept {
    resolveSymbols();
    if (!g_resolvedOk || g_unregister == nullptr) return;
    for (const CardSpec& spec : kCards) g_unregister(std::string_view(spec.id));
    g_registeredIds.clear();
    g_cardsDone = false;
}

#if defined(SPZR_NEWER_SUPPORT)
void setRuntimeModId(std::string_view modId) noexcept {
    try {
        if (!modId.empty()) {
            runtimeModIdStorage().assign(modId.data(), modId.size());
        } else {
            runtimeModIdStorage().assign(spzr::version::Name.data(),
                                         spzr::version::Name.size());
        }
    } catch (...) {
    }
}
#endif

bool configValue(std::string_view moduleId, std::string_view key, bool fallback) noexcept {
    // Config state is mirrored locally: the launcher exposes no stable getter, so
    // the FeatureState snapshot filled by our own onConfigChanged sinks is the
    // authority. FeatureSnapshot is the only public read path.
    const sprbedrock::bedrock::FeatureSnapshot snap =
        sprbedrock::bedrock::FeatureState::instance().get();
    if (moduleId == kOcclusionId || moduleId == "spzr.occlusion") {
        if (key.empty()) return snap.occlusion;
        if (key == "soundOcclusion") return snap.soundOcclusion;
        if (key == "occlusionLowpass") return snap.occlusionLowpass;
    }
    if ((moduleId == kOcclusionVolumeId || moduleId == "spzr.occlusion_volume") && key.empty()) {
        return snap.occlusionVolume;
    }
    if ((moduleId == kDopplerId || moduleId == "spzr.doppler") && key.empty()) return snap.doppler;
#if !defined(SPZR_NEWER_SUPPORT)
    if (moduleId == kWaterDrowningId && key.empty()) return snap.waterDrowning;
#endif
    if ((moduleId == kEchoId || moduleId == "spzr.echo") && key.empty()) return snap.echo;
    if ((moduleId == kReverbId || moduleId == "spzr.reverb") && key.empty()) return snap.reverb;
    return fallback;
}

const char* registerSymbolName() noexcept { return kRegisterMangled; }
const char* unregisterSymbolName() noexcept { return kUnregisterMangled; }

} // namespace spzr::launcher
