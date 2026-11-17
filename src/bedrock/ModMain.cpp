#include "bedrock/BedrockRuntime.hpp"
#include "bedrock/FeatureState.hpp"
#include "sprz/DiagLog.hpp"
#include "sprz/Log.hpp"
#include "sprz/Version.hpp"

#include <pl/Mod.hpp>
#include <AL/alc.h>
#include <AL/alext.h>

namespace {
class SoundPhysicZeroRemasteredMod final {
public:
    bool load(pl::mod::ModContext& context) {
        // Point the diagnostic file at the mod's own folder before anything logs,
        // so the whole session - including this line - is captured on disk.
        sprz::diag::setDirectory(context.modRootPath().string());
        sprz::diag::openSession(sprz::version::Version.data(),
                                sprz::version::TargetMinecraftVersion.data());
        context.logger().info("{} {} loading for Bedrock {}",
                              sprz::version::Name, sprz::version::Version,
                              sprz::version::TargetMinecraftVersion);
        SPRZ_LOGI("diagnostic log: {}", sprz::diag::fileEnabled()
                                             ? "enabled"
                                             : "disabled (mod directory not writable)");

        // Pull real OpenAL Soft ALC code into the mod image and ask it to
        // enumerate its backend without opening a second output stream. This
        // verifies the in-process OpenAL runtime only; it does NOT reroute FMOD.
        const ALCchar* device = alcGetString(nullptr, ALC_DEFAULT_DEVICE_SPECIFIER);
        const bool hasLoopback = alcIsExtensionPresent(nullptr, "ALC_SOFT_loopback") == ALC_TRUE;
        void* loopbackOpen = alcGetProcAddress(nullptr, "alcLoopbackOpenDeviceSOFT");
        SPRZ_LOGI("OpenAL Soft embedded probe: default_device='{}', loopback={}, loopback_entrypoint={}",
                  device ? device : "(none)", hasLoopback, loopbackOpen != nullptr);
        const bool modulesRegistered = sprbedrock::bedrock::registerFeatureModules();
        context.logger().info("SPRZ feature toggles registered: {}", modulesRegistered);
        SPRZ_LOGI("SPRZ feature toggles registered: {}", modulesRegistered);
        // An initial state table: even if the game dies a second later, the file
        // holds what the mod thought the world looked like at load time.
        sprz::diag::dumpState("mod load");
        return sprbedrock::bedrock::BedrockRuntime::instance().load();
    }

    bool enable(pl::mod::ModContext& context) {
        SPRZ_LOGI("SPRZ enabled; attaching Bedrock world hooks");
        return sprbedrock::bedrock::BedrockRuntime::instance().enable();
    }

    bool disable(pl::mod::ModContext& context) {
        SPRZ_LOGI("SPRZ disabling; removing hooks");
        return sprbedrock::bedrock::BedrockRuntime::instance().disable();
    }

    bool unload(pl::mod::ModContext& context) {
        context.logger().info("SPRZ unloading");
        sprz::diag::dumpState("mod unload");
        sprz::diag::flushIfDue();
        sprz::diag::shutdown();
        sprbedrock::bedrock::unregisterFeatureModules();
        return sprbedrock::bedrock::BedrockRuntime::instance().unload();
    }
};

SoundPhysicZeroRemasteredMod g_mod;
}

PL_REGISTER_MOD(SoundPhysicZeroRemasteredMod, g_mod)
