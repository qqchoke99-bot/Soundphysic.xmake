#include "spr/AcousticEvaluator.hpp"
#include <cmath>
#include <cstdio>
using namespace sprbedrock::spr;
// Deterministic directional paths: a subset of initial rays hits either of two
// material groups, with unobstructed paths to the listener. Swapping materials
// should shift the relative weighting without changing ray count.
struct ReflectionWorld final : IBlockWorld {
    bool swap = false;
    bool bounce = false;
    RayHit raycast(Vec3 from, Vec3 to, const BlockPos* ignore) const noexcept override {
        const Vec3 source{0,0,0}, listener{0,0,6};
        if (!ignore && (from-source).lengthSquared() < 1e-8 &&
            (to-listener).lengthSquared() < 1e-8)
            return {true, {0,0,3}, {0,0,-1}, {0,0,3}};
        if (ignore && (from-source).lengthSquared() < 1e-8) {
            const Vec3 direction = (to-from).normalized();
            return {true, source + direction * 3.0, direction * -1.0,
                    {direction.x > 0 ? 1 : -1, 0, 0}};
        }
        if (ignore && bounce) {
            const Vec3 direction = (to - from).normalized();
            return {true, from + direction * 2.0, direction * -1.0,
                    {from.x > 0 ? 1 : -1, 0, 0}};
        }
        return {};
    }
    MaterialAcoustics acousticsAtRayHit(BlockPos p, Vec3, Vec3) const noexcept override {
        const bool hard = (p.x > 0) != swap;
        return {hard ? 1.5f : 0.1f, 1.0f, !hard, false};
    }
    float occlusion(BlockPos) const noexcept override { return 1; }
    float reflectivity(BlockPos) const noexcept override { return 0.5f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }
};
int main() {
    ReflectionWorld w;
    SoundInput input{}; input.source={0,0,0}; input.listener={0,0,6};
    SoundPhysicsConfig c{}; c.soundOcclusion=false; c.environmentEvaluationRayCount=32;
    c.environmentEvaluationRayBounces=2; c.materialWeightedDirections=true;
    c.redirectNonOccludedSounds=false;
    const auto a=AcousticEvaluator::evaluate(w,c,input);
    w.swap=true;
    const auto b=AcousticEvaluator::evaluate(w,c,input);
    w.bounce=true;
    const auto multi=AcousticEvaluator::evaluate(w,c,input);
    const bool ok=a.redirected && b.redirected && a.effectiveSource.x > 0 &&
                  b.effectiveSource.x < 0 && a.environmentRayCount==b.environmentRayCount &&
                  multi.redirected && multi.environmentRayCount > b.environmentRayCount &&
                  std::isfinite(multi.effectiveSource.x);

    // RT Audio acoustic mode. Realistic must change the result on the SAME rays, and
    // Legacy must stay exactly where it was: 6 m of air costs the 8 kHz band a few
    // percent, and nothing else in Legacy may move at all.
    SoundPhysicsConfig legacyCfg = c;
    legacyCfg.acousticMode = AcousticMode::Legacy;
    SoundPhysicsConfig realCfg = c;
    realCfg.acousticMode = AcousticMode::Realistic;
    w.bounce = false;
    const auto legacy = AcousticEvaluator::evaluate(w, legacyCfg, input);
    const auto legacyAgain = AcousticEvaluator::evaluate(w, legacyCfg, input);
    const auto real = AcousticEvaluator::evaluate(w, realCfg, input);
    const bool legacyStable = legacy.sendCutoff == legacyAgain.sendCutoff &&
                              legacy.sendGain == legacyAgain.sendGain &&
                              legacy.directCutoff == legacyAgain.directCutoff;
    const bool airDimsHighs = real.sendCutoff[3] < legacy.sendCutoff[3] &&
                              real.sendCutoff[3] > 0.80f && legacy.sendCutoff[3] <= 1.0f;
    const bool directHeld = real.directCutoff <= legacy.directCutoff + 1.0e-6f;
    const bool modeOk = legacyStable && airDimsHighs && directHeld;
    std::printf("acoustic mode: %s (HF send %.4f legacy -> %.4f realistic)\n",
                modeOk ? "PASS" : "FAIL", legacy.sendCutoff[3], real.sendCutoff[3]);
    std::printf("material reflection direction: %s (%.3f / %.3f; %u casts)\n", ok?"PASS":"FAIL",
                a.effectiveSource.x,b.effectiveSource.x,a.environmentRayCount);
    return (ok && modeOk) ? 0 : 1;
}
