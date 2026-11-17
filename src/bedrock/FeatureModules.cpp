#include "bedrock/FeatureState.hpp"

#include "launcher/LauncherMenu.hpp"
#include "sprz/Log.hpp"

namespace sprbedrock::bedrock {

// The menu is owned by the launcher's preloader, so registration is delegated to
// the launcher-matched ABI shim in src/launcher. Feature toggles keep working at
// their defaults when the launcher's registerModule cannot be resolved.
bool registerFeatureModules() noexcept {
    const bool ok = sprz::launcher::registerLauncherMenu();
    if (ok) {
        SPRZ_LOGI("feature module registration: reverb, echo, occlusion (+lowpass), "
                  "occlusion_volume, doppler");
    } else {
        static bool g_warnedUnavailable = false;
        if (!g_warnedUnavailable) {
            g_warnedUnavailable = true;
            SPRZ_LOGW("feature module registration unavailable; using default toggles");
        }
    }
    return ok;
}

void unregisterFeatureModules() noexcept {
    sprz::launcher::unregisterLauncherMenu();
}

} // namespace sprbedrock::bedrock
