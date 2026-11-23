// Compile the menu implementation into this test so its actual config callbacks,
// including save/restore, are exercised without a launcher or Android runtime.
#include "../src/launcher/LauncherMenu.cpp"

#include <cstdio>
#include <cstdlib>

int main() {
    using namespace sprbedrock;
    char directory[] = "/tmp/spzr-ray-test-XXXXXX";
    if (!mkdtemp(directory)) return 1;
    const std::string file = std::string(directory) + "/ray-master.settings";
    spzr::launcher::setRayMasterDirectory(directory);
    spzr::launcher::applyRayMasterConfig("basic", "33");
    spzr::launcher::applyRayMasterConfig("directional", "137");
    spzr::launcher::applyRayMasterConfig("primary", "19");
    spzr::launcher::applyRayMasterConfig("occlusion", "29");
    spzr::launcher::applyRayMasterConfig("preset", "1");
    auto& state = bedrock::FeatureState::instance();
    state.setCustomRayCounts({32, 90, 24, 20});
    state.setRayPreset(spr::RayPreset::Default);
    spzr::launcher::setRayMasterDirectory(directory);
    const auto restored = state.get();
    const auto counts = restored.effectiveRayCounts();
    bool ok = restored.rayPreset == spr::RayPreset::Custom && counts.basic == 33 &&
              counts.directional == 137 && counts.primary == 19 && counts.occlusion == 29;
    spzr::launcher::applyRayMaster(false);
    ok = ok && state.get().rayPreset == spr::RayPreset::Custom;
    spzr::launcher::applyRayMasterConfig("preset", "2");
    state.setRayPreset(spr::RayPreset::Default);
    spzr::launcher::setRayMasterDirectory(directory);
    ok = ok && state.get().rayPreset == spr::RayPreset::High &&
         state.get().effectiveRayCounts().occlusion == 32;
    // Legacy settings above the new caps load safely without changing other fields.
    if (auto* legacy = std::fopen(file.c_str(), "w")) {
        std::fprintf(legacy, "SPZR_RAY_MASTER 1 1 200 200 19 29\n");
        std::fclose(legacy);
        spzr::launcher::setRayMasterDirectory(directory);
        const auto old = state.get();
        ok = ok && old.rayPreset == spr::RayPreset::Custom &&
             old.customRayCounts.basic == 100 && old.customRayCounts.directional == 150 &&
             old.customRayCounts.primary == 19 && old.customRayCounts.occlusion == 29;
    } else ok = false;
    std::remove(file.c_str());
    std::remove(directory);
    std::printf("Ray Master persistence: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
