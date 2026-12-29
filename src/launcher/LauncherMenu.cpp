// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "launcher/LauncherMenu.hpp"

#include "launcher/MenuAbi.hpp"

#include <dlfcn.h>
#include <time.h>

#include <atomic>
#include <cstdint>
#include <charconv>
#include <cstdio>
#include <mutex>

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
using SetSchemaFn = bool (*)(std::string_view, std::string_view);

// The launcher exports these from the preloader it loads into the process. They
// are resolved at run time instead of being left as undefined symbols so the mod
// still loads (and still logs) on a launcher build that predates the mod menu.
RegisterFn g_register = nullptr;
UnregisterFn g_unregister = nullptr;
SetSchemaFn g_setSchema = nullptr;
bool g_raySchemaActive = false;
std::mutex g_raySettingsMutex;
std::string g_raySettingsPath;
// RT Audio (Beta) card: reverb type choice (Legacy / Modern). Same on-disk
// pattern as the Ray Master settings so an explicit save exists even when the
// launcher does not replay config values on startup.
bool g_rtAudioSchemaActive = false;
std::mutex g_rtAudioSettingsMutex;
std::string g_rtAudioSettingsPath;
// Last time refreshRtAudioSchema re-sent the card schema. The launcher
// re-applies defaultEnabled (false for this card) when it processes a schema
// update, which arrives as onToggle(false) - applyRtAudio ignores that
// auto-off inside a short window so config changes can refresh the schema
// without switching the feature off, while a deliberate user toggle still
// works (it never lands in the window).
std::atomic<std::uint64_t> g_rtSchemaSetNs{0};

void saveRtAudioSettings() noexcept {
    try {
        std::lock_guard<std::mutex> lock(g_rtAudioSettingsMutex);
        if (g_rtAudioSettingsPath.empty()) return;
        const auto snapshot = sprbedrock::bedrock::FeatureState::instance().get();
        const auto temporary = g_rtAudioSettingsPath + ".tmp";
        auto* file = std::fopen(temporary.c_str(), "w");
        if (!file) { SPZR_LOGW("RT Audio settings could not be opened for writing"); return; }
        const int written = std::fprintf(file, "SPZR_RT_AUDIO 3 %u %u %u %u %u\n",
            static_cast<unsigned>(snapshot.reverbType),
            snapshot.soundVisualization ? 1u : 0u,
            snapshot.voxelShapes ? 1u : 0u,
            static_cast<unsigned>(snapshot.rtAudioMode),
            static_cast<unsigned>(snapshot.acousticMode));
        const int closed = std::fclose(file);
        if (written < 0 || closed != 0 ||
            std::rename(temporary.c_str(), g_rtAudioSettingsPath.c_str()) != 0) {
            std::remove(temporary.c_str());
            SPZR_LOGW("RT Audio settings could not be saved");
        }
    } catch (...) {
        SPZR_LOGW("RT Audio settings could not be saved");
    }
}

void saveRayMasterSettings() noexcept {
    try {
        std::lock_guard<std::mutex> lock(g_raySettingsMutex);
        if (g_raySettingsPath.empty()) return;
        const auto snapshot = sprbedrock::bedrock::FeatureState::instance().get();
        const auto& c = snapshot.customRayCounts;
        const auto temporary = g_raySettingsPath + ".tmp";
        auto* file = std::fopen(temporary.c_str(), "w");
        if (!file) { SPZR_LOGW("Ray Master settings could not be opened for writing"); return; }
        const int written = std::fprintf(file, "SPZR_RAY_MASTER 1 %u %u %u %u %u\n",
            static_cast<unsigned>(snapshot.rayPreset), c.basic, c.directional, c.primary, c.occlusion);
        const int closed = std::fclose(file);
        if (written < 0 || closed != 0 || std::rename(temporary.c_str(), g_raySettingsPath.c_str()) != 0) {
            std::remove(temporary.c_str());
            SPZR_LOGW("Ray Master settings could not be saved");
        }
    } catch (...) {
        SPZR_LOGW("Ray Master settings could not be saved");
    }
}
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

    bool loadedNow = false;
    void* handle = dlopen(kPreloaderSoname, RTLD_NOW | RTLD_NOLOAD);
    if (handle == nullptr) {
        handle = dlopen(kPreloaderSoname, RTLD_NOW);
        loadedNow = (handle != nullptr);
    }
    if (handle == nullptr) {
        SPZR_LOGW("launcher menu: {} not loadable yet ({}); will retry",
                  kPreloaderSoname, dlerror() ? dlerror() : "unknown");
        g_nextRetryNs = nowNs() + 1'000'000'000ULL;
        return;
    }

    g_register = nullptr;
    g_unregister = nullptr;
    // V2 is optional; older preloaders continue to receive legacy ConfigEntry sliders.
    g_setSchema = reinterpret_cast<SetSchemaFn>(dlsym(handle,
        "_ZN2pl7modmenu19setConfigSchemaJsonENSt6__ndk117basic_string_viewIcNS1_11char_traitsIcEEEES5_"));
    if (!g_setSchema) g_setSchema = reinterpret_cast<SetSchemaFn>(dlsym(handle,
        "_ZN2pl7modmenu19setConfigSchemaJsonESt17basic_string_viewIcSt11char_traitsIcEES4_"));
    for (const char* candidate : kRegisterAlternatives) {
        g_register = reinterpret_cast<RegisterFn>(dlsym(handle, candidate));
        if (g_register != nullptr) break;
    }
    for (const char* candidate : kUnregisterAlternatives) {
        g_unregister = reinterpret_cast<UnregisterFn>(dlsym(handle, candidate));
        if (g_unregister != nullptr) break;
    }
    if (!loadedNow) {
        dlclose(handle);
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
constexpr const char* kRtAudioId = "spzr_ns.rt_audio";
constexpr const char* kHrtfId = "spzr_ns.hrtf";
constexpr const char* kRayMasterId = "spzr_ns.ray_master";
#else
constexpr const char* kReverbId = "spzr.reverb";
constexpr const char* kEchoId = "spzr.echo";
constexpr const char* kOcclusionId = "spzr.occlusion";
constexpr const char* kOcclusionVolumeId = "spzr.occlusion_volume";
constexpr const char* kDopplerId = "spzr.doppler";
constexpr const char* kRtAudioId = "spzr.rt_audio";
constexpr const char* kHrtfId = "spzr.hrtf";
constexpr const char* kRayMasterId = "spzr.ray_master";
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
void applyRtAudio(bool on) {
    if (!on) {
        const auto last = g_rtSchemaSetNs.load(std::memory_order_relaxed);
        const auto now = nowNs();
        constexpr std::uint64_t kReplayWindowNs = 1'500'000'000ULL;
        if (last != 0 && now >= last && now - last < kReplayWindowNs) {
            SPZR_LOGW(
                "RT Audio: ignoring launcher auto-off {} ms after a schema "
                "update (defaultEnabled replay); user toggle unaffected",
                static_cast<unsigned>((now - last) / 1'000'000ULL));
            return;
        }
    }
    sprbedrock::bedrock::FeatureState::instance().setRtAudio(on);
    SPZR_LOGI("feature toggle: {} = {}", kRtAudioId, on);
}
// Reverb type choice on the RT Audio card: 0 = Legacy Reverb (baseline SPR
// room voicing), 1 = Modern Reverb (SPP-style measured early/late shaping).
// Bounded unsigned values only; labels are fixed, so no untrusted input is
// interpolated into logs or JSON.
void applyRtAudioConfig(std::string_view key, std::string_view text) {
    // The launcher may replay stored config under a type-prefixed key
    // ("slider_int_reverbType") and with the visible choice label instead of
    // the numeric value. Accept both spellings so a startup replay can never
    // silently miss and leave a stale value, and log anything unrecognized
    // instead of dropping it without a trace.
    std::string_view name = key;
    if (const auto underscore = name.rfind('_');
        underscore != std::string_view::npos && underscore + 1 < name.size()) {
        name = name.substr(underscore + 1);
    }
    unsigned value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    const bool numeric =
        parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
    auto& state = sprbedrock::bedrock::FeatureState::instance();
    if (name == "reverbType") {
        if (numeric) {
            if (value > 1) return;
        } else if (text == "Legacy Reverb" || text == "Legacy") {
            value = 0;
        } else if (text == "Modern Reverb" || text == "Modern") {
            value = 1;
        } else {
            SPZR_LOGW("RT Audio config: ignoring unrecognized reverbType value '{}'", text);
            return;
        }
        state.setReverbType(static_cast<sprbedrock::bedrock::ReverbType>(value));
        saveRtAudioSettings();
        SPZR_LOGI("feature config: {}.reverbType = {}", kRtAudioId,
                  value == 0 ? "Legacy Reverb" : "Modern Reverb");
        return;
    }
    if (name == "mode") {
        if (numeric) {
            if (value > 2) return;
        } else if (text == "Hybrid") {
            value = 0;
        } else if (text == "SPR") {
            value = 1;
        } else if (text == "SPP") {
            value = 2;
        } else {
            SPZR_LOGW("RT Audio config: ignoring unrecognized mode value '{}'", text);
            return;
        }
        state.setRtAudioMode(static_cast<sprbedrock::bedrock::RtAudioMode>(value));
        saveRtAudioSettings();
        SPZR_LOGI("feature config: {}.mode = {}", kRtAudioId,
                  value == 0 ? "Hybrid" : value == 1 ? "SPR" : "SPP");
        return;
    }
    if (name == "acoustics") {
        unsigned value = 0;
        if (text == "0" || text == "Legacy") {
            value = 0;
        } else if (text == "1" || text == "Realistic") {
            value = 1;
        } else {
            SPZR_LOGW("RT Audio config: ignoring unrecognized acoustics value '{}'", text);
            return;
        }
        state.setAcousticMode(value == 1 ? sprbedrock::bedrock::AcousticMode::Realistic
                                         : sprbedrock::bedrock::AcousticMode::Legacy);
        saveRtAudioSettings();
        SPZR_LOGI("feature config: {}.acoustics = {}", kRtAudioId,
                  value == 0 ? "Legacy" : "Realistic");
        return;
    }
    if (name == "soundViz") {
        if (numeric) {
            if (value > 1) return;
        } else if (text == "On") {
            value = 1;
        } else if (text == "Off") {
            value = 0;
        } else {
            SPZR_LOGW("RT Audio config: ignoring unrecognized soundViz value '{}'", text);
            return;
        }
        state.setSoundVisualization(value != 0);
        saveRtAudioSettings();
        SPZR_LOGI("feature config: {}.soundViz = {}", kRtAudioId,
                  value != 0 ? "On" : "Off");
        return;
    }
    if (name == "voxelShapes") {
        if (numeric) {
            if (value > 1) return;
        } else if (text == "On") {
            value = 1;
        } else if (text == "Off") {
            value = 0;
        } else {
            SPZR_LOGW("RT Audio config: ignoring unrecognized voxelShapes value '{}'", text);
            return;
        }
        state.setVoxelShapes(value != 0);
        saveRtAudioSettings();
        SPZR_LOGI("feature config: {}.voxelShapes = {}", kRtAudioId,
                  value != 0 ? "On" : "Off");
        return;
    }
    if (!key.empty()) {
        SPZR_LOGW("RT Audio config: ignoring unknown key '{}'", key);
    }
}
// The launcher consumes JSON synchronously. Values are bounded unsigned integers;
// all strings and labels are fixed, so no untrusted input is interpolated into JSON.
std::string rayMasterSchema() {
    const auto snapshot = sprbedrock::bedrock::FeatureState::instance().get();
    const auto& counts = snapshot.customRayCounts;
    const unsigned preset = static_cast<unsigned>(snapshot.rayPreset);
    std::string result = R"json({"version":2,"default_category":"quality","categories":[{"id":"quality","title":"Preset"},{"id":"room","title":"Reverb & Echo"},{"id":"occlusion","title":"Occlusion"}],"nodes":[{"id":"preset","key":"preset","title":"Ray Master preset","description":"Ray counts are requested maxima. Basic uses at most 68 starting rays and directional at most 68; both may adapt lower. Room casts share a 400-cast limit. Occlusion is separate.","category":"quality","type":"choice","style":"dropdown","default_value":"0","current_value":")json";
    result += std::to_string(preset);
    result += R"json(","options":[{"value":"0","label":"Default"},{"value":"1","label":"Custom"},{"value":"2","label":"High"}]})json";
    if (snapshot.rayPreset == sprbedrock::spr::RayPreset::Custom) {
        const auto slider = [&](const char* key, const char* title, const char* category,
                                unsigned value, unsigned def, unsigned min, unsigned max) {
            result += R"json(,{"id":")json"; result += key;
            result += R"json(","key":")json"; result += key;
            result += R"json(","title":")json"; result += title;
            result += R"json(","description":"Only used by the Custom preset.","category":")json";
            result += category;
            result += R"json(","type":"slider_int","default_value":")json";
            result += std::to_string(def);
            result += R"json(","current_value":")json"; result += std::to_string(value);
            result += R"json(","min_value":")json"; result += std::to_string(min);
            result += R"json(","max_value":")json"; result += std::to_string(max);
            result += R"json(","step":"1"})json";
        };
        slider("basic", "Basic environment rays", "room", counts.basic, 32, 17, 68);
        slider("directional", "Directional rays", "room", counts.directional, 68, 17, 68);
        slider("primary", "Primary rays per stage", "room", counts.primary, 24, 8, 32);
        slider("occlusion", "Occlusion ray limit", "occlusion", counts.occlusion, 20, 1, 32);
    }
    result += "]}";
    return result;
}

void refreshRayMasterSchema() noexcept {
    if (!g_setSchema) return;
    // Avoid re-entrant schema updates if the launcher reports a value during refresh.
    static thread_local bool refreshing = false;
    if (refreshing) return;
    refreshing = true;
    try {
        const auto schema = rayMasterSchema();
        g_raySchemaActive = g_setSchema(kRayMasterId, schema);
    } catch (...) {
        g_raySchemaActive = false;
    }
    refreshing = false;
}

// V2 schema for the RT Audio (Beta) card: the reverb type dropdown. Older
// preloaders without setSchema keep the legacy 0/1 slider from buildCard.
std::string rtAudioSchema() {
    const auto snapshot = sprbedrock::bedrock::FeatureState::instance().get();
    const unsigned type = static_cast<unsigned>(snapshot.reverbType);
    const unsigned viz = snapshot.soundVisualization ? 1u : 0u;
    const unsigned shapes = snapshot.voxelShapes ? 1u : 0u;
    std::string result =
        R"json({"version":2,"default_category":"quality","categories":[)json"
        R"json({"id":"quality","title":"RT Audio (Beta)"}],"nodes":[)json";
    result +=
        R"json({"id":"reverbType","key":"reverbType","title":"Reverb type",)json"
        R"json("description":"Legacy Reverb keeps the baseline SPR room voicing (bit-identical to the shipped mix). )json"
        R"json(Modern Reverb runs the SPP room probe and shapes the early-reflection cluster, late delay, )json"
        R"json(gain and size from its measured early/late returns. Applies only while RT Audio (Beta) is on.",)json"
        R"json("category":"quality","type":"choice","style":"dropdown","default_value":")json";
    result += std::to_string(type);
    result +=
        R"json(","current_value":")json";
    result += std::to_string(type);
    result +=
        R"json(","options":[{"value":"0","label":"Legacy Reverb"},)json"
        R"json({"value":"1","label":"Modern Reverb"}]})json";
    const unsigned mode = static_cast<unsigned>(snapshot.rtAudioMode);
    result +=
        R"json(,{"id":"mode","key":"mode","title":"Mode",)json"
        R"json("description":"Who drives the reverb while Modern Reverb is active. Hybrid (default) = SPR evaluator authority with SPP modulation - the shipped blend. SPR = SPP probe off, pure SPR voicing. SPP = the SPP probe's measured RT60/diffuse/port drive decay, density and echo while SPR still gates authorization. Applies only while RT Audio (Beta) is on and Reverb type = Modern Reverb.",)json"
        R"json("category":"quality","type":"choice","style":"dropdown","default_value":")json";
    result += std::to_string(mode);
    result +=
        R"json(","current_value":")json";
    result += std::to_string(mode);
    result +=
        R"json(","options":[{"value":"0","label":"Hybrid"},)json"
        R"json({"value":"1","label":"SPR"},)json"
        R"json({"value":"2","label":"SPP"}]})json";
    // Acoustic mode: the per-sound physics model. Separate from the reverb type and from
    // the SPR/SPP choice above, and Legacy (the shipped behaviour) unless asked for.
    const unsigned acoustics = static_cast<unsigned>(snapshot.acousticMode);
    result +=
        R"json(,{"id":"acoustics","key":"acoustics","title":"Mode",)json"
        R"json("description":"Legacy (default) = the shipped acoustics, unchanged. Realistic = physics on the same rays: sound takes real travel time to arrive, distance falloff follows 1/r instead of a linear ramp, air absorbs highs faster than lows, walls block highs harder than lows, and soft materials scatter echoes instead of mirroring them.",)json"
        R"json("category":"quality","type":"choice","style":"dropdown","default_value":"0",)json"
        R"json("current_value":")json";
    result += std::to_string(acoustics);
    result +=
        R"json(","options":[{"value":"0","label":"Legacy"},)json"
        R"json({"value":"1","label":"Realistic"}]})json";
    result +=
        R"json(,{"id":"soundViz","key":"soundViz","title":"Sound visualization",)json"
        R"json("description":"Accessibility: casts rays outward from audible sounds and marks the surfaces they strike. )json"
        R"json(Dot size scales with loudness; dot class follows the sound name (mob, block, ambient, music). )json"
        R"json(Dots are written to the diagnostic log; on-screen drawing needs a future render hook.",)json"
        R"json("category":"quality","type":"choice","style":"dropdown","default_value":")json";
    result += std::to_string(viz);
    result +=
        R"json(","current_value":")json";
    result += std::to_string(viz);
    result +=
        R"json(","options":[{"value":"0","label":"Off"},)json"
        R"json({"value":"1","label":"On"}]})json";
    result +=
        R"json(,{"id":"voxelShapes","key":"voxelShapes","title":"Voxel shapes","description":"Precise per-block collision shapes (doors, slabs, stairs, fences) for occlusion and room probes. Off skips the game's shape collector for speed; blocks then use the simple solid check (doors count as open, partial blocks lose their precise outline).","category":"quality","type":"choice","style":"dropdown","default_value":")json";
    result += std::to_string(shapes);
    result +=
        R"json(","current_value":")json";
    result += std::to_string(shapes);
    result += R"json(","options":[{"value":"0","label":"Off"},{"value":"1","label":"On"}]})json";
    result += "]}";
    return result;
}

void refreshRtAudioSchema() noexcept {
    if (!g_setSchema) return;
    static thread_local bool refreshing = false;
    if (refreshing) return;
    refreshing = true;
    try {
        const auto schema = rtAudioSchema();
        g_rtAudioSchemaActive = g_setSchema(kRtAudioId, schema);
        g_rtSchemaSetNs.store(nowNs(), std::memory_order_relaxed);
    } catch (...) {
        g_rtAudioSchemaActive = false;
    }
    refreshing = false;
}

void applyRayMaster(bool on) {
    // This card configures quality; toggling it must not erase saved choices or
    // disable reverb. Its last chosen preset remains active.
    (void)on;
    if (g_raySchemaActive) refreshRayMasterSchema();
}

void applyRayMasterConfig(std::string_view key, std::string_view text) {
    unsigned value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) return;
    auto& state = sprbedrock::bedrock::FeatureState::instance();
    if (key == "preset") {
        if (value <= 2) {
            state.setRayPreset(static_cast<sprbedrock::spr::RayPreset>(value));
            saveRayMasterSettings();
        }
        return;
    }
    auto counts = state.get().customRayCounts;
    if (key == "basic") counts.basic = value;
    else if (key == "directional") counts.directional = value;
    else if (key == "primary") counts.primary = value;
    else if (key == "occlusion") counts.occlusion = value;
    else return;
    state.setCustomRayCounts(counts);
    saveRayMasterSettings();
}
void applyHrtf(bool on) {
    sprbedrock::bedrock::FeatureState::instance().setHrtf(on);
    SPZR_LOGI("feature toggle: {} = {}", kHrtfId, on);
}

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

constexpr std::array<CardSpec, 8> kCards{{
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
    {kRayMasterId, "Ray Master",
     "Preset: 0 Default, 1 Custom, 2 High. Occlusion limit: 20 Default, 32 High. "
     "Custom sliders only affect Custom. Basic uses at most 68 and directional at most 68 starting rays; room casts share a 400-cast limit.",
     true, false, &applyRayMaster, nullptr},
    {kRtAudioId, "RT Audio (Beta)",
     "Beta: traces reflections from each sound source and plays them as discrete "
     "early reflections, so reverb starts when the first reflection arrives instead "
     "of instantly. Reverb type: Legacy (baseline SPR room voicing) or Modern "
     "(SPP-style measured early/late shaping). Sound visualization marks the "
     "surfaces audible sounds strike (accessibility). Changes how the mix "
     "sounds - off by default.", false,
     false, &applyRtAudio, nullptr},
    {kHrtfId, "HRTF (Beta)",
     "Beta: binaural spatial audio for positioned 3D game sounds. Requires OpenAL "
     "Soft HRTF support; unpositioned sounds retain their original FMOD path.", false,
     false, &applyHrtf, nullptr},
}};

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

    if (std::string_view(spec.id) == kRayMasterId) {
        const auto addSlider = [&](const char* key, const char* title, const char* value,
                                   const char* min, const char* max) {
            abi::ConfigEntry e;
            e.key = key;
            e.displayName = title;
            e.type = abi::ConfigType::SliderInt;
            e.defaultValue = value;
            e.minValue = min;
            e.maxValue = max;
            info.configs.push_back(std::move(e));
        };
        const auto saved = sprbedrock::bedrock::FeatureState::instance().get();
        const auto preset = std::to_string(static_cast<unsigned>(saved.rayPreset));
        const auto basic = std::to_string(saved.customRayCounts.basic);
        const auto directional = std::to_string(saved.customRayCounts.directional);
        const auto primary = std::to_string(saved.customRayCounts.primary);
        const auto occlusion = std::to_string(saved.customRayCounts.occlusion);
        addSlider("preset", "Preset: 0 Default / 1 Custom / 2 High", preset.c_str(), "0", "2");
        addSlider("basic", "Custom: Basic rays", basic.c_str(), "17", "68");
        addSlider("directional", "Custom: Directional rays", directional.c_str(), "17", "68");
        addSlider("primary", "Custom: Primary rays per stage", primary.c_str(), "8", "32");
        addSlider("occlusion", "Custom: Occlusion ray limit", occlusion.c_str(), "1", "32");
        info.onConfigChanged = [](std::string_view, std::string_view key, std::string_view value) {
            applyRayMasterConfig(key, value);
            if (g_raySchemaActive) refreshRayMasterSchema();
        };
    }

    if (std::string_view(spec.id) == kRtAudioId) {
        // Legacy fallback for preloaders without the V2 schema: a 0/1 slider,
        // the same pattern as Ray Master's preset slider. The V2 schema choice
        // (Legacy Reverb / Modern Reverb) supersedes it when available.
        // The defaults carry the values restored from rt-audio.settings, so a
        // launcher that replays defaults on startup re-applies the saved choice
        // instead of clobbering it back to Legacy/Off after every relaunch.
        const auto saved = sprbedrock::bedrock::FeatureState::instance().get();
        const std::string savedType =
            std::to_string(static_cast<unsigned>(saved.reverbType));
        const std::string savedViz = saved.soundVisualization ? "1" : "0";
        const std::string savedShapes = saved.voxelShapes ? "1" : "0";
        abi::ConfigEntry e;
        e.key = "reverbType";
        e.displayName = "Reverb type: 0 Legacy Reverb / 1 Modern Reverb";
        e.type = abi::ConfigType::SliderInt;
        e.defaultValue = savedType;
        e.minValue = "0";
        e.maxValue = "1";
        info.configs.push_back(std::move(e));
        abi::ConfigEntry mode;
        mode.key = "mode";
        mode.displayName = "Mode: 0 Hybrid / 1 SPR / 2 SPP (Modern only)";
        mode.type = abi::ConfigType::SliderInt;
        mode.defaultValue =
            std::to_string(static_cast<unsigned>(saved.rtAudioMode));
        mode.minValue = "0";
        mode.maxValue = "2";
        info.configs.push_back(std::move(mode));
        abi::ConfigEntry acousticsEntry;
        acousticsEntry.key = "acoustics";
        acousticsEntry.displayName = "Acoustics: 0 Legacy (default) / 1 Realistic";
        acousticsEntry.type = abi::ConfigType::SliderInt;
        acousticsEntry.defaultValue =
            std::to_string(static_cast<unsigned>(saved.acousticMode));
        acousticsEntry.minValue = "0";
        acousticsEntry.maxValue = "1";
        info.configs.push_back(std::move(acousticsEntry));
        abi::ConfigEntry viz;
        viz.key = "soundViz";
        viz.displayName = "Sound visualization: 0 Off / 1 On (accessibility)";
        viz.type = abi::ConfigType::SliderInt;
        viz.defaultValue = savedViz;
        viz.minValue = "0";
        viz.maxValue = "1";
        info.configs.push_back(std::move(viz));
        abi::ConfigEntry shapes;
        shapes.key = "voxelShapes";
        shapes.displayName = "Voxel shapes: 0 Off / 1 On (precise doors, slabs, stairs)";
        shapes.type = abi::ConfigType::SliderInt;
        shapes.defaultValue = savedShapes;
        shapes.minValue = "0";
        shapes.maxValue = "1";
        info.configs.push_back(std::move(shapes));
        info.onConfigChanged = [](std::string_view, std::string_view key,
                                  std::string_view value) {
            applyRtAudioConfig(key, value);
            // Re-send the schema so the launcher commits the picked value in
            // its UI - without the refresh, changes bounce back on card
            // reopen (device-reported: "I can't change anything"). The schema
            // update also makes the launcher re-apply defaultEnabled=false,
            // which used to switch RT Audio off mid-change; applyRtAudio now
            // ignores that auto-off inside a short window after the schema
            // set, so both the value sync and the feature switch survive.
            if (g_rtAudioSchemaActive) refreshRtAudioSchema();
        };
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

void setRayMasterDirectory(std::string_view directory) noexcept {
    try {
        // RT Audio settings live beside the Ray Master file and are restored
        // first: the reverb type must not depend on the Ray Master file existing.
        {
            std::lock_guard<std::mutex> rtLock(g_rtAudioSettingsMutex);
            g_rtAudioSettingsPath = std::string(directory);
            if (!g_rtAudioSettingsPath.empty()) {
                if (g_rtAudioSettingsPath.back() != '/') g_rtAudioSettingsPath += '/';
                g_rtAudioSettingsPath += "rt-audio.settings";
                auto* rtFile = std::fopen(g_rtAudioSettingsPath.c_str(), "r");
                if (!rtFile) {
                    SPZR_LOGI("RT Audio settings not present yet ({}); using defaults",
                              g_rtAudioSettingsPath);
                }
                if (rtFile) {
                    unsigned version = 0, reverbType = 0, soundViz = 0, shapes = 1;
                    unsigned mode = 0;
                    unsigned acoustics = 0;
                    // Appended mode field: version stays 3, so older builds
                    // still read the first four fields fine, and a 4-field
                    // file (pre-mode) simply leaves mode at its Hybrid
                    // default.
                    const int rtFields = std::fscanf(
                        rtFile, "SPZR_RT_AUDIO %u %u %u %u %u %u", &version,
                        &reverbType, &soundViz, &shapes, &mode, &acoustics);
                    std::fclose(rtFile);
                    auto& state = sprbedrock::bedrock::FeatureState::instance();
                    if (rtFields >= 4 && version == 3 && reverbType <= 1 &&
                        soundViz <= 1 && shapes <= 1 &&
                        (rtFields == 4 || mode <= 2) && (rtFields < 6 || acoustics <= 1)) {
                        state.setReverbType(
                            static_cast<sprbedrock::bedrock::ReverbType>(reverbType));
                        state.setSoundVisualization(soundViz != 0);
                        state.setVoxelShapes(shapes != 0);
                        if (rtFields >= 5)
                            state.setRtAudioMode(
                                static_cast<sprbedrock::bedrock::RtAudioMode>(mode));
                        // 4/5-field files predate the acoustics mode: they stay Legacy,
                        // which is exactly the behaviour they were saved under.
                        if (rtFields >= 6)
                            state.setAcousticMode(
                                acoustics == 1
                                    ? sprbedrock::bedrock::AcousticMode::Realistic
                                    : sprbedrock::bedrock::AcousticMode::Legacy);
                        SPZR_LOGI(
                            "RT Audio settings restored: reverbType={} ({}) soundViz={} "
                            "voxelShapes={} mode={} acoustics={}",
                            reverbType, reverbType == 0 ? "Legacy" : "Modern",
                            soundViz != 0 ? "On" : "Off",
                            shapes != 0 ? "On" : "Off",
                            rtFields >= 5 ? mode : 0u,
                            rtFields >= 6 && acoustics == 1 ? "Realistic" : "Legacy");
                    } else if (rtFields == 3 && version == 2 && reverbType <= 1 && soundViz <= 1) {
                        // Version 2 files predate the voxel-shapes bit (default On).
                        state.setReverbType(
                            static_cast<sprbedrock::bedrock::ReverbType>(reverbType));
                        state.setSoundVisualization(soundViz != 0);
                        SPZR_LOGI(
                            "RT Audio settings restored: reverbType={} ({}) soundViz={}",
                            reverbType, reverbType == 0 ? "Legacy" : "Modern",
                            soundViz != 0 ? "On" : "Off");
                    } else if (rtFields == 2 && version == 1 && reverbType <= 1) {
                        // Version 1 files predate the sound-visualization bit.
                        state.setReverbType(
                            static_cast<sprbedrock::bedrock::ReverbType>(reverbType));
                        SPZR_LOGI("RT Audio settings restored: reverbType={} ({})",
                                  reverbType, reverbType == 0 ? "Legacy" : "Modern");
                    } else {
                        SPZR_LOGW("RT Audio settings invalid; using defaults");
                    }
                }
            }
        }
        std::lock_guard<std::mutex> lock(g_raySettingsMutex);
        g_raySettingsPath = std::string(directory);
        if (g_raySettingsPath.empty()) return;
        if (g_raySettingsPath.back() != '/') g_raySettingsPath += '/';
        g_raySettingsPath += "ray-master.settings";
        auto* file = std::fopen(g_raySettingsPath.c_str(), "r");
        if (!file) return;
        unsigned version = 0, preset = 0;
        sprbedrock::spr::RayCounts counts{};
        const int fields = std::fscanf(file, "SPZR_RAY_MASTER %u %u %u %u %u %u",
            &version, &preset, &counts.basic, &counts.directional, &counts.primary, &counts.occlusion);
        std::fclose(file);
        if (fields != 6 || version != 1 || preset > 2) {
            SPZR_LOGW("Ray Master settings invalid; using defaults");
            return;
        }
        auto& state = sprbedrock::bedrock::FeatureState::instance();
        state.setCustomRayCounts(counts);
        state.setRayPreset(static_cast<sprbedrock::spr::RayPreset>(preset));
        const auto restored = state.get().customRayCounts;
        SPZR_LOGI("Ray Master settings restored: preset={} basic={} directional={} primary={} occlusion={}",
                  preset, restored.basic, restored.directional, restored.primary, restored.occlusion);
    } catch (...) {
        SPZR_LOGW("Ray Master settings could not be restored");
    }
}

bool registerLauncherMenu() noexcept {
    // Once every card is in, stop talking to the launcher entirely.
    if (g_cardsDone) return true;
    if (!g_resolvedOk && !retryReady()) return false;
    resolveSymbols();
    if (!g_resolvedOk) return false;

    try {
        bool all = true;
        int succeeded = 0;
        for (const CardSpec& spec : kCards) {
            if (g_registeredIds.count(spec.id) != 0) {
                ++succeeded;
                continue;
            }
            // Each card is constructed, registered and then destroyed inside this
            // scope; the launcher copies what it keeps.
            const abi::ModuleInfo info = buildCard(spec);
            const bool ok = g_register(info);
            SPZR_LOGI("launcher menu card '{}' registered: {}", spec.id, ok);
            if (!ok) {
                SPZR_LOGW("launcher menu card '{}' rejected by preloader: modId='{}' "
                          "configs={} defaultEnabled={} descriptionLen={}",
                          spec.id, activeModId(), static_cast<int>(info.configs.size()),
                          spec.defaultEnabled,
                          static_cast<int>(std::strlen(spec.description)));
                all = false;
            } else {
                g_registeredIds.insert(spec.id);
                if (std::string_view(spec.id) == kRayMasterId && g_setSchema) {
                    refreshRayMasterSchema();
                    if (!g_raySchemaActive)
                        SPZR_LOGW("Ray Master V2 schema unavailable; using legacy controls");
                } else if (std::string_view(spec.id) == kRtAudioId && g_setSchema) {
                    refreshRtAudioSchema();
                    if (!g_rtAudioSchemaActive)
                        SPZR_LOGW("RT Audio V2 schema unavailable; using legacy controls");
                }
                ++succeeded;
            }
        }
        if (all) g_cardsDone = true;
        if (!all) {
            SPZR_LOGW("launcher menu: {} of {} SPZR cards were rejected",
                      static_cast<int>(kCards.size()) - succeeded,
                      static_cast<int>(kCards.size()));
        }
        return all;
    } catch (...) {
        SPZR_LOGW("launcher menu: registration aborted on unexpected exception");
        return false;
    }
}

void unregisterLauncherMenu() noexcept {
    resolveSymbols();
    if (!g_resolvedOk || g_unregister == nullptr) return;
    for (const CardSpec& spec : kCards) g_unregister(std::string_view(spec.id));
    g_registeredIds.clear();
    g_raySchemaActive = false;
    g_rtAudioSchemaActive = false;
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
    if ((moduleId == kEchoId || moduleId == "spzr.echo") && key.empty()) return snap.echo;
    if ((moduleId == kReverbId || moduleId == "spzr.reverb") && key.empty()) return snap.reverb;
    if ((moduleId == kHrtfId || moduleId == "spzr.hrtf" ||
         moduleId == "spzr_ns.hrtf") && key.empty()) return snap.hrtf;
    return fallback;
}

const char* registerSymbolName() noexcept { return kRegisterMangled; }
const char* unregisterSymbolName() noexcept { return kUnregisterMangled; }

} // namespace spzr::launcher
