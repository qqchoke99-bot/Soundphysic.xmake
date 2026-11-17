#pragma once

// Menu registration against the *launcher's* preloader.
//
// Deliberately header-light: this header must not pull in MenuAbi.hpp (and thus
// pl::modmenu / the full ABI mirror) into every translation unit that merely
// wants to call registerLauncherMenu().

#include <string_view>

namespace sprz::launcher {

// Registers the five SPRZ cards with the launcher's mod menu.
// Returns false if the launcher's registerModule could not be resolved; the
// caller treats that as a soft failure (audio toggles stay at their defaults).
bool registerLauncherMenu() noexcept;

// The exact mangled symbols looked up with dlsym, exposed so a host test can pin them
// against the compiler's mangling. A wrong string cannot fail at compile time; it only
// fails as a silent "not exported" at run time.
const char* registerSymbolName() noexcept;
const char* unregisterSymbolName() noexcept;

void unregisterLauncherMenu() noexcept;

// Reads the current value of one of our config entries, falling back to
// `fallback` when the launcher cannot be queried.
bool configValue(std::string_view moduleId, std::string_view key, bool fallback) noexcept;

} // namespace sprz::launcher
