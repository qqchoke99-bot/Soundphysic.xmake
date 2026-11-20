// Guards the mangled symbol names the launcher menu depends on.
//
// The Mod Menu never appeared on device. The log said:
//   launcher menu: libpreloader.so loaded but registerModule not exported; will retry
// which reads like a load-order or ABI problem. It was neither: the symbol name being
// looked up was malformed. `ModuleInfo` is ten characters, so the Itanium mangling
// must carry a `10` length prefix, and the constant said `6`. dlsym therefore never
// matched, no error was raised, and the retry loop reported "not exported" forever
// while the export sat there under its real name.
//
// A wrong string cannot fail at compile time, so this test pins it against the
// documented mangling rules for the exact declarations the SDK uses.

#include <cstdio>
#include <cstring>
#include <string>

#include "launcher/LauncherMenu.hpp"

namespace {

// Itanium substitution: pl::modmenu::registerModule(ModuleInfo const&)
//   _ZN 2pl 7modmenu 14registerModule E RK NS0_ 10ModuleInfo E
//                            ^14 = len("registerModule")  ^10 = len("ModuleInfo")
bool checkRegisterName() {
    const std::string name = spzr::launcher::registerSymbolName();
    struct Part {
        const char* text;
        const char* why;
    };
    const Part parts[] = {
        {"_ZN2pl7modmenu14registerModule", "namespace/function prefix"},
        {"RKNS0_", "const ref to a type in the enclosing namespace"},
        {"10ModuleInfo", "length prefix must match the 10-character type name"},
        {"E", "terminating E"},
    };
    for (const auto& part : parts) {
        if (name.find(part.text) == std::string::npos) {
            std::fprintf(stderr, "[launcher] registerModule symbol is malformed: missing '%s' (%s)\n"
                                 "[launcher]   got: %s\n",
                         part.text, part.why, name.c_str());
            return false;
        }
    }
    // The exact bug that shipped: a 6-character prefix on a 10-character name.
    if (name.find("6ModuleInfo") != std::string::npos) {
        std::fprintf(stderr,
                     "[launcher] registerModule symbol uses the old malformed prefix "
                     "'6ModuleInfo' (the type name is 10 characters): %s\n",
                     name.c_str());
        return false;
    }
    return true;
}

bool checkUnregisterName() {
    const std::string name = spzr::launcher::unregisterSymbolName();
    if (name.find("_ZN2pl7modmenu16unregisterModule") == std::string::npos) {
        std::fprintf(stderr, "[launcher] unregisterModule prefix wrong: %s\n", name.c_str());
        return false;
    }
    // std::string_view under libc++ (the NDK's stdlib) is mangled with the __ndk1
    // abi tag. The previous constant used the libstdc++ spelling and could not match.
    if (name.find("__ndk1") == std::string::npos) {
        std::fprintf(stderr,
                     "[launcher] unregisterModule symbol does not use the libc++ __ndk1 "
                     "abi tag, so it cannot match the NDK-built preloader: %s\n",
                     name.c_str());
        return false;
    }
    return true;
}

}  // namespace

int main() {
    const bool ok = checkRegisterName() && checkUnregisterName();
    if (ok)
        std::printf("[launcher] symbols: %s , %s\n", spzr::launcher::registerSymbolName(),
                    spzr::launcher::unregisterSymbolName());
    return ok ? 0 : 1;
}
