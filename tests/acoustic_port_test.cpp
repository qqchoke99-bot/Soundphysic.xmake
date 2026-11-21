#include "spr/AcousticEvaluator.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {
struct Cell {
    sprbedrock::spr::BlockPos p;
    float occ = 1.0f;
    float refl = 0.5f;
};

class TestWorld : public sprbedrock::spr::IBlockWorld {
public:
    using BlockPos = sprbedrock::spr::BlockPos;
    using RayHit = sprbedrock::spr::RayHit;
    using Vec3 = sprbedrock::spr::Vec3;
    std::vector<Cell> cells;
    bool underwater = false;

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        const Vec3 d = to - from;
        double bestT = 2.0;
        RayHit best{};
        for (const Cell& cell : cells) {
            if (ignore && cell.p.x == ignore->x && cell.p.y == ignore->y && cell.p.z == ignore->z) continue;
            const std::array<double, 3> o{from.x, from.y, from.z};
            const std::array<double, 3> delta{d.x, d.y, d.z};
            const std::array<double, 3> lo{static_cast<double>(cell.p.x), static_cast<double>(cell.p.y), static_cast<double>(cell.p.z)};
            const std::array<double, 3> hi{lo[0] + 1.0, lo[1] + 1.0, lo[2] + 1.0};
            double tmin = 0.0, tmax = 1.0;
            int hitAxis = -1;
            double hitSign = 0.0;
            bool intersects = true;
            for (int axis = 0; axis < 3; ++axis) {
                if (std::abs(delta[axis]) < 1.0e-12) {
                    if (o[axis] < lo[axis] || o[axis] > hi[axis]) intersects = false;
                    continue;
                }
                double a = (lo[axis] - o[axis]) / delta[axis];
                double b = (hi[axis] - o[axis]) / delta[axis];
                double sign = -1.0;
                if (a > b) { std::swap(a, b); sign = 1.0; }
                if (a > tmin) { tmin = a; hitAxis = axis; hitSign = sign; }
                tmax = std::min(tmax, b);
                if (tmin > tmax) intersects = false;
            }
            if (!intersects || tmin < 0.0 || tmin > 1.0 || tmin >= bestT || hitAxis < 0) continue;
            bestT = tmin;
            best.hit = true;
            best.point = from + d * tmin;
            best.normal = hitAxis == 0 ? Vec3{hitSign, 0, 0} :
                          hitAxis == 1 ? Vec3{0, hitSign, 0} : Vec3{0, 0, hitSign};
            best.block = cell.p;
        }
        return best;
    }
    float occlusion(BlockPos p) const noexcept override {
        for (const auto& c : cells) if (same(c.p, p)) return c.occ;
        return 0.0f;
    }
    float reflectivity(BlockPos p) const noexcept override {
        for (const auto& c : cells) if (same(c.p, p)) return c.refl;
        return 0.5f;
    }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return underwater; }
private:
    static bool same(BlockPos a, BlockPos b) noexcept {
        return a.x == b.x && a.y == b.y && a.z == b.z;
    }
};

class ProfileWorld final : public TestWorld {
public:
    sprbedrock::spr::MaterialAcoustics profile{};
    sprbedrock::spr::MaterialAcoustics acousticsAt(BlockPos) const noexcept override {
        return profile;
    }
};

// Deterministic synthetic world: environment rays hit a reflective plane, and
// each reflected hit has a clear ray back to the listener. Occlusion is disabled
// separately in the test so this fake does not model unrelated wall attenuation.
class VisibleReflectorWorld final : public sprbedrock::spr::IBlockWorld {
public:
    using BlockPos = sprbedrock::spr::BlockPos;
    using RayHit = sprbedrock::spr::RayHit;
    using Vec3 = sprbedrock::spr::Vec3;
    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        if (!ignore) return {};
        return {true, from + (to - from) * 0.5, {0.0, 1.0, 0.0}, {100, 100, 100}};
    }
    float occlusion(BlockPos) const noexcept override { return 0.0f; }
    float reflectivity(BlockPos) const noexcept override { return 0.8f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }
};
}

int main() {
    int checks = 0, failures = 0;
    auto check = [&](bool ok, const char* label) {
        ++checks;
        if (!ok) { ++failures; std::fprintf(stderr, "FAIL: %s\n", label); }
    };
    auto near = [](double a, double b, double eps = 1.0e-4) { return std::abs(a - b) <= eps; };

    using namespace sprbedrock::spr;
    SoundPhysicsConfig config;
    config.environmentEvaluationRayCount = 8;
    config.environmentEvaluationRayBounces = 2;
    SoundInput input;
    input.source = {0.5, 0.5, 0.5};
    input.listener = {4.5, 0.5, 0.5};
    input.sourceMaxDistance = 64.0f;

    TestWorld clear;
    const auto dry = AcousticEvaluator::evaluate(clear, config, input);
    check(dry.evaluated, "clear-world sound is evaluated");
    check(near(dry.occlusion, 0.0), "clear-world direct path has zero occlusion");
    check(near(dry.directCutoff, 1.0), "clear-world direct path stays unfiltered");
    check(near(dry.directGain, 1.0), "clear-world direct gain stays neutral");
    check(std::all_of(dry.sendGain.begin(), dry.sendGain.end(), [&](float v) { return near(v, 0.0); }),
          "open sky/no hits produces no reverb sends");
    check(near(dry.echoEnergy, 0.0) && near(dry.echoSendGain, 0.0) && dry.echoWetDb <= -78.0f,
          "open sky/no returns produces no discrete Echo send");
    check(near(dry.airAbsorption, config.airAbsorption), "air-absorption setting is forwarded");

    SoundInput relative = input;
    relative.relative = true;
    check(!AcousticEvaluator::evaluate(clear, config, relative).evaluated,
          "relative/UI-style sound bypasses world acoustics");
    SoundInput ambient = input;
    ambient.ambient = true;
    check(!AcousticEvaluator::evaluate(clear, config, ambient).evaluated,
          "ambient sound obeys upstream opt-in default");
    SoundInput far = input;
    far.source = {-600.0, 0.0, 0.0};
    check(!AcousticEvaluator::evaluate(clear, config, far).evaluated,
          "out-of-range sound is skipped");

    TestWorld wall;
    wall.cells.push_back({{2, 0, 0}, 1.0f, 0.8f});
    SoundPhysicsConfig strict = config;
    strict.strictOcclusion = true;
    const auto occluded = AcousticEvaluator::evaluate(wall, strict, input);
    check(occluded.evaluated && near(occluded.occlusion, 1.0),
          "one solid wall contributes one upstream occlusion unit");
    check(occluded.directCutoff < 0.06f, "block absorption muffles the direct path");
    check(occluded.directGain > 0.12f && occluded.directGain < 0.15f,
          "one full block has realistic broadband transmission (-17.4 dB), not a barely audible 2.6 dB loss");
    check(occluded.occlusionRayCount == 2, "strict occlusion traces through the hit then confirms clear path");

    // Approximate the reported scene: a four-block-wide, two-block-tall wall on a
    // 30-block source/listener line. The clear-path control uses the exact same range.
    TestWorld twoHighBarrier;
    for (int y = 64; y <= 65; ++y) {
        for (int z = -1; z <= 2; ++z) {
            twoHighBarrier.cells.push_back({{15, y, z}, 1.0f, 0.8f});
        }
    }
    SoundInput farInput;
    farInput.source = {0.5, 65.5, 0.5};
    farInput.listener = {30.5, 65.5, 0.5};
    SoundPhysicsConfig farConfig = config;
    farConfig.occlusionVolume = 1.0f;
    const auto farBlocked = AcousticEvaluator::evaluateDirectOcclusion(
        twoHighBarrier, farConfig, farInput, OcclusionModeFlags{});
    const auto farOpen = AcousticEvaluator::evaluateDirectOcclusion(
        clear, farConfig, farInput, OcclusionModeFlags{});
    check(near(farBlocked.occlusion, 1.0) && farBlocked.directGain < 0.14f,
          "runtime ray bundle detects a 4-wide by 2-high barrier at 30 blocks and attenuates one wall");
    check(near(farOpen.directGain, 1.0),
          "same 30-block range remains unchanged with a clear path");

    TestWorld fourDeepBarrier;
    for (int x = 15; x <= 18; ++x) {
        for (int y = 64; y <= 65; ++y) {
            for (int z = -1; z <= 2; ++z) {
                fourDeepBarrier.cells.push_back({{x, y, z}, 1.0f, 0.8f});
            }
        }
    }
    const auto farDeepBlocked = AcousticEvaluator::evaluateDirectOcclusion(
        fourDeepBarrier, farConfig, farInput, OcclusionModeFlags{});
    check(near(farDeepBlocked.occlusion, 4.0) && farDeepBlocked.directGain < 0.001f,
          "four solid layers suppress direct transmission at 30 blocks without a distance mute");

    ProfileWorld customMaterial;
    customMaterial.cells.push_back({{2, 0, 0}, 1.0f, 0.8f});
    customMaterial.profile = MaterialAcoustics{0.75f, 0.25f, true, false};
    const auto customMaterialResult = AcousticEvaluator::evaluateDirectOcclusion(
        customMaterial, farConfig, input, OcclusionModeFlags{});
    check(near(customMaterialResult.occlusion, 0.25) &&
              near(customMaterialResult.directGain, std::exp(-0.5), 1.0e-5),
          "direct evaluator uses a block's own MaterialAcoustics absorption profile");

    SoundPhysicsConfig softVolume = strict;
    softVolume.occlusionVolume = 0.0f;
    const auto trappedQuiet = AcousticEvaluator::evaluate(wall, softVolume, input);
    check(trappedQuiet.directGain < occluded.directGain,
          "Occlusion Volume makes trapped sound quieter");
    check(near(AcousticEvaluator::evaluate(clear, softVolume, input).directGain, dry.directGain),
          "Occlusion Volume does not attenuate an unobstructed sound");
    SoundPhysicsConfig noLowpass = strict;
    noLowpass.occlusionLowpass = false;
    const auto trappedNoLowpass = AcousticEvaluator::evaluate(wall, noLowpass, input);
    check(near(trappedNoLowpass.directCutoff, 1.0),
          "Occlusion Lowpass toggle disables wall low-pass independently");
    check(near(trappedNoLowpass.directGain, occluded.directGain),
          "disabling only the low-pass does not disable broadband wall transmission");
    SoundPhysicsConfig noOcclusion = strict;
    noOcclusion.soundOcclusion = false;
    const auto noWallEffect = AcousticEvaluator::evaluate(wall, noOcclusion, input);
    check(near(noWallEffect.occlusion, 0.0) && near(noWallEffect.directGain, 1.0),
          "Sound Occlusion toggle bypasses wall attenuation");

    VisibleReflectorWorld reflector;
    SoundPhysicsConfig echoConfig = config;
    echoConfig.soundOcclusion = false;
    const auto echo = AcousticEvaluator::evaluate(reflector, echoConfig, input);
    check(echo.echoEnergy > 0.0005f && echo.echoSendGain > 0.0f && echo.echoWetDb > -78.0f,
          "visible traced reflections create a distinct measured Echo send");
    check(echo.echoDelay >= 0.020f && echo.echoDelay <= 0.207f &&
          echo.echoFeedback > 0.0f && echo.echoFeedback <= 0.18f,
          "measured Echo parameters remain within conservative OpenAL EFX bounds");

    TestWorld water;
    water.underwater = true;
    const auto submerged = AcousticEvaluator::evaluate(water, config, input);
    check(near(submerged.directCutoff, 1.0 - config.underwaterFilter),
          "underwater filter applies upstream cutoff multiplier");
    check(near(submerged.directGain, std::pow(1.0 - config.underwaterFilter, 0.1)),
          "wall-transmission mapping preserves the previous mild underwater level treatment");
    check(near(submerged.echoSendGain, 0.0), "underwater state parks discrete Echo");

    SoundInput redirect = input;
    SoundPhysicsConfig directionConfig = config;
    directionConfig.redirectNonOccludedSounds = false;
    const auto noReflector = AcousticEvaluator::evaluate(clear, directionConfig, redirect);
    check(!noReflector.redirected, "direct path alone does not invent a reflected source position");

    std::printf("SPR acoustic core checks: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
