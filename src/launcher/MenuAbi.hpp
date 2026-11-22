// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

// Launcher-matched Mod Menu ABI.
//
// The preloader's *installed* ModMenu ABI is not the one shipped in
// references/preloader-android-0.2.2/include/pl/ModMenu.hpp (that header stops
// at onConfigChanged, sizeof == 224 on x86-64 / 240 on arm64 libc++).
// The launcher's build added a fourth callback, onKeybind, at the tail:
//
//   offset  field
//   0       std::string moduleId
//   32      std::string displayName
//   64      std::string description
//   96      std::string modId
//   128     bool defaultEnabled
//   129     bool hideInHudEditor
//   (pad)
//   136     std::vector<ConfigEntry> configs
//   160     onToggle
//   192     onConfigChanged
//   224     onKeybind          <-- missing from the 0.2.2 header
//
// Passing a 0.2.2-shaped ModuleInfo by reference is safe, but constructing one
// and letting the launcher read onKeybind at +224 read past the object, which
// produced the 0.1.4.2 SIGBUS in registerModule. This mirror is byte-for-byte
// identical to the launcher's struct so the tail slot is always live.
//
// The size guard is deliberately *relative*: an absolute number is wrong as soon
// as the standard library changes (std::function is 32 bytes on libstdc++ and 48
// on arm64 libc++), and hard-coding 256 is what broke the first fix attempt.

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace spzr::launcher::abi {

enum class ConfigType : std::uint32_t {
    Toggle, SliderInt, SliderFloat, Radio, Color, Keybind, Text, Button
};

struct ConfigEntry {
    std::string key;
    std::string displayName;
    ConfigType type{};
    std::string defaultValue;
    std::string minValue;
    std::string maxValue;
    std::string dependsOn;
};

// Historical 0.2.2 layout, kept only so the relative size assertion below can be
// expressed without magic numbers.
struct LegacyModuleInfoNoKeybind {
    std::string moduleId;
    std::string displayName;
    std::string description;
    std::string modId;
    bool defaultEnabled{};
    bool hideInHudEditor{};
    std::vector<ConfigEntry> configs;
    std::function<void(std::string_view, bool)> onToggle;
    std::function<void(std::string_view, std::string_view, std::string_view)> onConfigChanged;
};

// This MUST match pl::modmenu::ModuleInfo in the preloader SDK byte for byte.
//
// The extra onKeybind slot at the tail is deliberate and must stay. Appending a field
// after onConfigChanged does NOT shift any earlier offset, so a preloader built from
// the shorter 0.2.2 header still reads moduleId..onConfigChanged correctly; what it
// fixes is the opposite direction - the launcher's own build reads onKeybind at +224,
// and omitting it made that read run past the end of the object (the 0.1.4.2 SIGBUS).
struct ModuleInfo {
    std::string moduleId;
    std::string displayName;
    std::string description;
    std::string modId;
    bool defaultEnabled{};
    bool hideInHudEditor{};
    std::vector<ConfigEntry> configs;
    std::function<void(std::string_view, bool)> onToggle;
    std::function<void(std::string_view, std::string_view, std::string_view)> onConfigChanged;
    std::function<void(std::string_view, std::string_view, bool)> onKeybind;
};

using OnKeybind = std::function<void(std::string_view, std::string_view, bool)>;

static_assert(sizeof(ModuleInfo) ==
                  sizeof(LegacyModuleInfoNoKeybind) + sizeof(OnKeybind),
              "ModuleInfo must extend the 0.2.2 layout by exactly one callback slot");

} // namespace spzr::launcher::abi
