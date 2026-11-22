// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

// Menu registration against the *launcher's* preloader.
//
// Deliberately header-light: this header must not pull in MenuAbi.hpp (and thus
// pl::modmenu / the full ABI mirror) into every translation unit that merely
// wants to call registerLauncherMenu().

#include <string_view>

namespace spzr::launcher {

// Registers the SPZR cards with the launcher's mod menu.
// Returns false if the launcher's registerModule could not be resolved; the
// caller treats that as a soft failure (audio toggles stay at their defaults).
bool registerLauncherMenu() noexcept;

// Restore Ray Master before menu registration; stores choices under the mod root.
void setRayMasterDirectory(std::string_view directory) noexcept;

#if defined(SPZR_NEWER_SUPPORT)
// Binds the runtime mod id reported by LeviLauncher's ModContext (falling back
// to spzr::version::Name = "SPZR Newer Support") before card registration so
// ModuleInfo::modId always matches the active manifest identity.
void setRuntimeModId(std::string_view modId) noexcept;
#endif

// The exact mangled symbols looked up with dlsym, exposed so a host test can pin them
// against the compiler's mangling. A wrong string cannot fail at compile time; it only
// fails as a silent "not exported" at run time.
const char* registerSymbolName() noexcept;
const char* unregisterSymbolName() noexcept;

void unregisterLauncherMenu() noexcept;

// Reads the current value of one of our config entries, falling back to
// `fallback` when the launcher cannot be queried.
bool configValue(std::string_view moduleId, std::string_view key, bool fallback) noexcept;

} // namespace spzr::launcher
