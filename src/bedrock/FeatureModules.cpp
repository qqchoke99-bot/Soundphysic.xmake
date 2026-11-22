// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "bedrock/FeatureState.hpp"

#include "launcher/LauncherMenu.hpp"
#include "spzr/Log.hpp"

namespace sprbedrock::bedrock {

// The menu is owned by the launcher's preloader, so registration is delegated to
// the launcher-matched ABI shim in src/launcher. Feature toggles keep working at
// their defaults when the launcher's registerModule cannot be resolved.
bool registerFeatureModules() noexcept {
    const bool ok = spzr::launcher::registerLauncherMenu();
    if (ok) {
        SPZR_LOGI("feature module registration: reverb, echo, occlusion (+lowpass), "
                  "occlusion_volume, doppler, rt_audio (beta)");
    } else {
        static bool g_warnedUnavailable = false;
        if (!g_warnedUnavailable) {
            g_warnedUnavailable = true;
            SPZR_LOGW("feature module registration unavailable; using default toggles");
        }
    }
    return ok;
}

void unregisterFeatureModules() noexcept {
    spzr::launcher::unregisterLauncherMenu();
}

} // namespace sprbedrock::bedrock
