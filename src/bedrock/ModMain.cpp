// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "bedrock/BedrockRuntime.hpp"
#include "bedrock/FeatureState.hpp"
#include "launcher/LauncherMenu.hpp"
#include "spzr/DiagLog.hpp"
#include "spzr/Log.hpp"
#include "spzr/Version.hpp"

#include <pl/Mod.hpp>
#include <AL/alc.h>
#include <AL/alext.h>

namespace {
class SoundPhysicZeroRemasteredMod final {
public:
    bool load(pl::mod::ModContext& context) {
        // Point the diagnostic file at the mod's own folder before anything logs,
        // so the whole session - including this line - is captured on disk.
        spzr::diag::setDirectory(context.modRootPath().string());
        spzr::launcher::setRayMasterDirectory(context.modRootPath().string());
        spzr::diag::openSession(spzr::version::Version.data(),
                                spzr::version::TargetMinecraftVersion.data());
#if defined(SPZR_NEWER_SUPPORT)
        const std::string_view runtimeId = !context.id().empty()
                                               ? std::string_view(context.id())
                                               : (!context.name().empty()
                                                      ? std::string_view(context.name())
                                                      : spzr::version::Name);
        spzr::launcher::setRuntimeModId(runtimeId);
#endif
        context.logger().info("{} {} loading for Bedrock {}",
                              spzr::version::Name, spzr::version::Version,
                              spzr::version::TargetMinecraftVersion);
        SPZR_LOGI("diagnostic log: {}", spzr::diag::fileEnabled()
                                             ? "enabled"
                                             : "disabled (mod directory not writable)");

        // Pull real OpenAL Soft ALC code into the mod image and ask it to
        // enumerate its backend without opening a second output stream. This
        // verifies the in-process OpenAL runtime only; it does NOT reroute FMOD.
        const ALCchar* device = alcGetString(nullptr, ALC_DEFAULT_DEVICE_SPECIFIER);
        const bool hasLoopback = alcIsExtensionPresent(nullptr, "ALC_SOFT_loopback") == ALC_TRUE;
        void* loopbackOpen = alcGetProcAddress(nullptr, "alcLoopbackOpenDeviceSOFT");
        SPZR_LOGI("OpenAL Soft embedded probe: default_device='{}', loopback={}, loopback_entrypoint={}",
                  device ? device : "(none)", hasLoopback, loopbackOpen != nullptr);
        const bool modulesRegistered = sprbedrock::bedrock::registerFeatureModules();
        context.logger().info("SPZR feature toggles registered: {}", modulesRegistered);
        SPZR_LOGI("SPZR feature toggles registered: {}", modulesRegistered);
        // An initial state table: even if the game dies a second later, the file
        // holds what the mod thought the world looked like at load time.
        spzr::diag::dumpState("mod load");
        return sprbedrock::bedrock::BedrockRuntime::instance().load();
    }

    bool enable(pl::mod::ModContext& context) {
        SPZR_LOGI("SPZR enabled; attaching Bedrock world hooks");
        return sprbedrock::bedrock::BedrockRuntime::instance().enable();
    }

    bool disable(pl::mod::ModContext& context) {
        SPZR_LOGI("SPZR disabling; removing hooks");
        return sprbedrock::bedrock::BedrockRuntime::instance().disable();
    }

    bool unload(pl::mod::ModContext& context) {
        context.logger().info("SPZR unloading");
        spzr::diag::dumpState("mod unload");
        spzr::diag::flushIfDue();
        spzr::diag::shutdown();
        sprbedrock::bedrock::unregisterFeatureModules();
        return sprbedrock::bedrock::BedrockRuntime::instance().unload();
    }
};

SoundPhysicZeroRemasteredMod g_mod;
}

PL_REGISTER_MOD(SoundPhysicZeroRemasteredMod, g_mod)
