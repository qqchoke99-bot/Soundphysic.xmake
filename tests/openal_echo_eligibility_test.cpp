#include "audio/OpenAlEchoEligibility.hpp"

#include <cstdio>

int main() {
    using namespace sprbedrock::audio;
    int checks = 0, failures = 0;
    auto check = [&](bool pass, const char* label) {
        ++checks;
        if (!pass) { ++failures; std::fprintf(stderr, "FAIL: %s\n", label); }
    };

    OpenAlEchoEligibilityInput in{};
    in.enabled = true;
    in.screenKnown = true;
    in.hudVisible = true;
    in.openArea = false;
    in.acousticTargetActive = true;
    in.channelMode = kFmodMode3D;
    in.soundId = "mob.zombie.say";
    in.nsSinceLastUiSound = kUiTailGuardNs;
    in.reflectionAmount = 0.5f;
    in.echoEnergy = 0.01f;
    in.echoWetDb = -30.0f;
    check(shouldApplyOpenAlEcho(in), "measured, positioned world return is eligible");

    in.channelMode = kFmodMode2D;
    check(!shouldApplyOpenAlEcho(in) && shouldParkOpenAlEcho(in),
          "2D menu/UI channel is dry and parks Echo");
    in.channelMode = kFmodMode3D;
    in.soundId = "ui.button.click";
    check(!shouldApplyOpenAlEcho(in) && shouldParkOpenAlEcho(in),
          "UI sound ID stays dry even when channel claims 3D");
    in.soundId = "block.wooden_button.click_on";
    check(shouldApplyOpenAlEcho(in), "world block button sound is not misclassified as menu UI");
    in.soundId = "random.click";
    check(!shouldApplyOpenAlEcho(in), "menu click ID is excluded even outside the UI namespace");
    in.soundId = "mob.zombie.say";
    in.screenKnown = false;
    check(!shouldApplyOpenAlEcho(in) && shouldParkOpenAlEcho(in),
          "unknown screen state fails closed");
    in.screenKnown = true;
    in.hudVisible = false;
    check(!shouldApplyOpenAlEcho(in) && shouldParkOpenAlEcho(in),
          "non-HUD screen parks Echo");
    in.hudVisible = true;
    in.nsSinceLastUiSound = kUiTailGuardNs - 1;
    check(!shouldApplyOpenAlEcho(in) && shouldParkOpenAlEcho(in),
          "recent UI sound drains Echo tail under 600 ms guard");
    in.nsSinceLastUiSound = kUiTailGuardNs;
    in.echoEnergy = 0.0001f;
    check(!shouldApplyOpenAlEcho(in), "no measured echo return means no invented Echo");
    in.echoEnergy = 0.01f;
    in.openArea = true;
    check(!shouldApplyOpenAlEcho(in), "open area does not receive Echo");

    std::printf("SPZR OpenAL Echo eligibility: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
