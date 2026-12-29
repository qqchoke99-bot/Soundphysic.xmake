// SPDX-License-Identifier: GPL-3.0-only
#include "spr/AcousticEvaluator.hpp"
#include "spr/ReflectionMaterial.hpp"
#include "spr/PermeationProbe.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace sprbedrock::spr {
namespace {
constexpr float kPhi = 1.618033988F;
constexpr double kRayDistance = 256.0;
constexpr double kEpsilon = 1.0e-9;

// How much of one wall's obstruction a one-block opening is worth. Half means a listener
// lined up through a small hole hears the source attenuated as though 0.5 walls stood in
// the way: audible through the gap, clearly not an open doorway. See the aperture block in
// evaluateDirectOcclusion for why this exists at all.
constexpr double kApertureFraction = 0.5;
// How far off the primary sightline the aperture probe looks. One block: wide enough that
// a one-block hole cannot let it through, small enough to stay a property of the opening
// rather than of the whole wall.
constexpr double kApertureSwingMetres = 1.0;

BlockPos containing(Vec3 p) noexcept {
    return {static_cast<int>(std::floor(p.x)), static_cast<int>(std::floor(p.y)),
            static_cast<int>(std::floor(p.z))};
}

Vec3 reflect(Vec3 dir, Vec3 normal) noexcept {
    return dir - normal * (2.0 * dir.dot(normal));
}

float clamp01(float v) noexcept { return std::clamp(v, 0.0f, 1.0f); }

// Broadband wall transmission accumulates exponentially per material obstruction.
// There is intentionally no nonzero floor: a thick barrier must not remain almost
// transparent just because the live FMOD path is being evaluated per source.
float wallTransmissionGain(double occlusion, double blockAbsorption) noexcept {
    return static_cast<float>(std::exp(-2.0 * std::max(0.0, occlusion) *
                                        std::clamp(blockAbsorption, 0.1, 4.0)));
}

// Upstream runOcclusion: continue tracing from each collision, advancing a tiny
// epsilon along the ray into the just-hit voxel so negative-axis face boundaries
// (e.g. x=6.0 between solid blocks 6 and 5) never ping-pong between the two blocks.
double runOcclusion(const IBlockWorld& world, const SoundPhysicsConfig& c,
                    Vec3 from, Vec3 to, AcousticResult& result) noexcept {
    double accumulated = 0.0;
    Vec3 origin = from;
    BlockPos last = containing(from);
    const Vec3 rayStep = (to - from).normalized() * 1.0e-4;
    for (std::uint32_t i = 0; i < c.maxOcclusionRays; ++i) {
        if ((to - origin).lengthSquared() <= 1.0e-6) break;
        const Vec3 segmentFrom = origin;
        const RayHit hit = world.raycast(segmentFrom, to, &last);
        ++result.occlusionRayCount;
        if (!hit.hit) break;
        ++result.blockHitCount;
        const MaterialAcoustics profile =
            world.acousticsAtRayHit(hit.block, segmentFrom, to);
        last = hit.block;
        origin = hit.point + rayStep;
        float material = std::max(0.0f, profile.absorption);
        if (!world.sturdyFace(hit.block, hit.normal) && !profile.sealed) {
            material *= c.nonFullBlockOcclusionFactor;
        }
        accumulated += material;
        if (accumulated > c.maxOcclusion) break;
    }
    return accumulated;
}

double calculateOcclusion(const IBlockWorld& world, const SoundPhysicsConfig& c,
                          const SoundInput& in, AcousticResult& result) noexcept {
    if (c.strictOcclusion) {
        return std::min(runOcclusion(world, c, in.source, in.listener, result),
                        static_cast<double>(c.maxOcclusion));
    }
    double variation = c.occlusionVariation;
    if (in.blockCategory) variation = std::max(variation, 0.49);
    double best = runOcclusion(world, c, in.source, in.listener, result);
    if (variation > 0.0) {
        for (int x : {-1, 1}) for (int y : {-1, 1}) for (int z : {-1, 1}) {
            const Vec3 offset{variation * x, variation * y, variation * z};
            best = std::min(best, runOcclusion(world, c, in.source + offset,
                                               in.listener + offset, result));
        }
    }

    // Aperture attenuation.
    //
    // `best` is a minimum over the offset sightlines, so a listener lined up through a
    // one-block hole reads as occlusion 0.0 - a perfectly clear path, as if the wall were
    // not there at all. Measured against a 1x1 hole through a 2-block wall, an on-axis
    // listener got gain 1.000 and cutoff 1.000. Real sound squeezing through a small
    // opening is quieter and duller even on axis, because only a fraction of the wavefront
    // fits through.
    //
    // The primary sightline decides: it returns 0 only when the centre line genuinely
    // clears every wall. When it does, probe a wide swing around it. A sightline a full
    // block off still hitting a wall means the opening is narrower than a block, so the
    // path earns a sub-wall occlusion value instead of a free pass.
    //
    // The swing must be much wider than `occlusionVariation` (0.35 m by default): through a
    // one-block hole 8 m away, 0.35 m is only ~2 degrees and also clears the hole, so it
    // detects nothing. Only the blocking direction matters, so the probe stops at the first
    // hit. `strictOcclusion` returns above and never reaches this.
    if (best <= 1.0e-6 && variation > 0.0) {
        const double swing = std::max(variation, kApertureSwingMetres);
        double restricted = std::numeric_limits<double>::infinity();
        for (int x : {-1, 1}) for (int y : {-1, 1}) for (int z : {-1, 1}) {
            const Vec3 offset{swing * x, swing * y, swing * z};
            restricted = std::min(restricted, runOcclusion(world, c, in.source + offset,
                                                           in.listener + offset, result));
            if (restricted <= 1.0e-6) break;
        }
        if (std::isfinite(restricted) && restricted > 1.0e-6) {
            // Half a wall reads as an opening rather than a doorway: loud enough to hear the
            // sound coming through, dull enough to hear the gap.
            best = std::min(restricted, static_cast<double>(c.maxOcclusion)) * kApertureFraction;
        }
    }

    return std::min(best, static_cast<double>(c.maxOcclusion));
}

bool sharesAirspace(const IBlockWorld& world, Vec3 from, Vec3 to,
                    Vec3& direction, AcousticResult& result) noexcept {
    const RayHit hit = world.raycast(from, to, nullptr);
    ++result.environmentRayCount;
    if (hit.hit) {
        (void)world.acousticsAtRayHit(hit.block, from, to);
        return false;
    }
    direction = from - to;
    return true;
}

struct DirectionAccumulator {
    Vec3 direct{};
    bool hasDirect = false;
    Vec3 weighted{};
    std::uint32_t shared = 0;

    void addDirect(Vec3 d) noexcept { direct = d; hasDirect = true; }
    void addShared(Vec3 direction, double pathLength, double maximumLength,
                   double materialWeight = 1.0) noexcept {
        const double length = pathLength + direction.length();
        if (length <= 0.0 || length > maximumLength || !std::isfinite(materialWeight) ||
            materialWeight <= 1.0e-6) return;
        ++shared;
        weighted = weighted + direction.normalized() * (materialWeight / (length * length));
    }
    bool position(Vec3 source, Vec3 listener, Vec3& out) const noexcept {
        if (shared == 0) return false;
        Vec3 sum = weighted;
        if (hasDirect) sum = sum + direct.normalized();
        const Vec3 dir = sum.normalized();
        if (dir.length() < 0.5) return false;
        out = listener + dir * (source - listener).length();
        return true;
    }
};

} // namespace

double Vec3::length() const noexcept { return std::sqrt(lengthSquared()); }
Vec3 Vec3::normalized() const noexcept {
    const double n = length();
    return n > kEpsilon ? *this * (1.0 / n) : Vec3{};
}

AcousticResult AcousticEvaluator::evaluate(const IBlockWorld& world,
                                           const SoundPhysicsConfig& rawConfig,
                                           const SoundInput& in) noexcept {
    const SoundPhysicsConfig c = validated(rawConfig);
    // RT Audio (Beta) acoustic mode. Legacy keeps every expression below exactly as it
    // shipped; Realistic swaps in the physics-based model. One flag, so there is no way
    // for a half-enabled combination to exist.
    const bool realistic = c.acousticMode == AcousticMode::Realistic;
    // Deterministic 0..1 hash of a world position, used by the diffuse scatter below so
    // the same geometry always produces the same path (no per-frame flicker, and host
    // tests stay reproducible).
    const auto hashUnit = [](Vec3 p) noexcept {
        std::uint64_t h = 1469598103934665603ull;
        const auto mixOne = [&h](double v) noexcept {
            std::uint64_t bits = 0;
            std::memcpy(&bits, &v, sizeof(bits));
            h = (h ^ bits) * 1099511628211ull;
        };
        mixOne(p.x); mixOne(p.y); mixOne(p.z);
        h ^= h >> 33; h *= 0xff51afd7ed558ccdull; h ^= h >> 33;
        return static_cast<double>(h & 0xFFFFFFull) / static_cast<double>(0x1000000ull);
    };
    AcousticResult out;
    out.effectiveSource = in.source;
    if (!c.enabled || in.relative || (in.ambient && !c.evaluateAmbientSounds) ||
        (in.source - in.listener).length() > c.maxSoundProcessingDistance ||
        c.environmentEvaluationRayCount == 0 || c.environmentEvaluationRayBounces == 0) {
        return out;
    }
    out.evaluated = true;

    const double absorption = static_cast<double>(c.blockAbsorption) * 3.0;
    const double occlusion = c.soundOcclusion
        ? calculateOcclusion(world, c, in, out) : 0.0;
    out.occlusion = occlusion;
    const float wallCutoff = static_cast<float>(std::exp(-occlusion * absorption));
    float directCutoff = c.occlusionLowpass ? wallCutoff : 1.0f;
    const bool sourceUnderwater = world.acousticsAt(containing(in.source)).fluid;
    if (in.listenerUnderwater || sourceUnderwater) {
        directCutoff *= 1.0f - c.underwaterFilter;
    }

    const std::uint32_t rays = c.environmentEvaluationRayCount;
    const std::uint32_t bounces = c.environmentEvaluationRayBounces;
    const double reciprocalTotal = 1.0 / (static_cast<double>(rays) * bounces);
    const double maxSharedLength = c.maxSoundProcessingDistance /
        std::max(0.1, static_cast<double>(c.attenuationFactor));
    const double goldenAngle = static_cast<double>(kPhi) * 2.0 * std::acos(-1.0);
    std::array<double, 4> sendGain{};
    std::array<double, 4> bounceReflectivity{};
    double echoEnergy = 0.0;
    double echoDelayWeighted = 0.0;
    double echoReflectivityWeighted = 0.0;
    DirectionAccumulator directions;
    const double directDistance = (in.source - in.listener).length();
    auto addEchoReturn = [&](Vec3 reflectionPoint, double pathToReflection,
                             double pathReflectivity) noexcept {
        const double pathLength = pathToReflection + (reflectionPoint - in.listener).length();
        const double excessPath = std::max(0.0, pathLength - directDistance);
        const double delay = excessPath / 343.0;
        // Sub-20 ms paths belong to the four-band early-reflection/reverb model,
        // not a discrete ECHO return. The OpenAL EFX Echo delay tops out at 207 ms.
        if (delay < 0.020 || pathReflectivity <= 0.0) return;
        const double boundedReflectivity = std::clamp(pathReflectivity, 0.0, 1.0);
        const double energy = 0.25 * (boundedReflectivity * 0.75 + 0.25) *
                              boundedReflectivity / (1.0 + excessPath * 0.015);
        const double weighted = energy * reciprocalTotal;
        echoEnergy += weighted;
        echoDelayWeighted += std::clamp(delay, 0.020, 0.207) * weighted;
        echoReflectivityWeighted += boundedReflectivity * weighted;
    }; 

    Vec3 directAirspace{};
    if (sharesAirspace(world, in.source, in.listener, directAirspace, out)) {
        directions.addDirect(directAirspace);
    }

    for (std::uint32_t i = 0; i < rays; ++i) {
        const double fi = static_cast<double>(i) / rays;
        const double longitude = goldenAngle * i;
        const double latitude = std::asin(fi * 2.0 - 1.0);
        const Vec3 direction{std::cos(latitude) * std::cos(longitude),
                             std::cos(latitude) * std::sin(longitude),
                             std::sin(latitude)};
        const Vec3 rayEnd = in.source + direction * kRayDistance;
        const BlockPos sourceBlock = containing(in.source);
        RayHit hit = world.raycast(in.source, rayEnd, &sourceBlock);
        ++out.environmentRayCount;
        if (!hit.hit) continue;
        ++out.blockHitCount;
        const MaterialAcoustics firstProfile =
            world.acousticsAtRayHit(hit.block, in.source, rayEnd);

        double totalDistance = (hit.point - in.source).length();
        BlockPos lastBlock = hit.block;
        Vec3 lastHit = hit.point;
        Vec3 lastNormal = hit.normal;
        Vec3 lastDirection = direction;
        Vec3 shared{};
        double directionRetention = c.materialWeightedDirections
            ? directionalReflectionRetention(firstProfile) : 1.0;
        const bool firstReturnVisible = sharesAirspace(
            world, hit.point + hit.normal * 0.001, in.listener, shared, out);
        if (firstReturnVisible) {
            directions.addShared(shared, totalDistance, maxSharedLength, directionRetention);
            addEchoReturn(hit.point, totalDistance,
                          std::max(0.0, static_cast<double>(firstProfile.reflectivity)));
        }
        double pathReflectivity = std::clamp(
            static_cast<double>(firstProfile.reflectivity), 0.0, 1.0);
        MaterialAcoustics lastProfile = firstProfile;
        // Whether the last bounce of this path has a clear line back to the listener. The
        // reverb send is only deposited for bounces that actually return to the listener;
        // see the gate below for why this matters.
        bool lastReturnVisible = firstReturnVisible;

        for (std::uint32_t j = 0; j < bounces; ++j) {
            Vec3 nextDirection = reflect(lastDirection, lastNormal).normalized();
            if (realistic && lastProfile.diffuse) {
                // Soft materials (wool, gravel, grass, leaves) scatter the return instead
                // of mirroring it. Bending part of the way toward the surface normal is a
                // cheap stand-in for a cosine lobe: the path fans out and loses the sharp
                // specular return, while staying deterministic - the same block face
                // always scatters the same way, so the tail never flickers frame to frame.
                const double scatter = 0.45 * hashUnit(lastHit);
                nextDirection = (nextDirection * (1.0 - scatter) + lastNormal * scatter)
                                    .normalized();
            }
            const Vec3 nextStart = lastHit;
            const Vec3 nextEnd = nextStart + nextDirection * kRayDistance;
            const RayHit next = world.raycast(nextStart, nextEnd, &lastBlock);
            ++out.environmentRayCount;
            const float reflectivity = std::max(0.0f, lastProfile.reflectivity);
            const float energyToPlayer = 0.25f * (reflectivity * 0.75f + 0.25f);

            if (!next.hit) {
                totalDistance += (lastHit - in.listener).length();
            } else {
                ++out.blockHitCount;
                const MaterialAcoustics nextProfile =
                    world.acousticsAtRayHit(next.block, nextStart, nextEnd);
                totalDistance += (next.point - lastHit).length();
                bounceReflectivity[j] += reflectivity;
                pathReflectivity *= std::clamp(
                    static_cast<double>(nextProfile.reflectivity), 0.0, 1.0);
                lastProfile = nextProfile;
                if (c.materialWeightedDirections)
                    directionRetention *= directionalReflectionRetention(nextProfile);
                lastHit = next.point;
                lastNormal = next.normal;
                lastDirection = nextDirection;
                lastBlock = next.block;
                const bool returnVisible = sharesAirspace(
                    world, next.point + next.normal * 0.001, in.listener, shared, out);
                lastReturnVisible = returnVisible;
                if (returnVisible) {
                    directions.addShared(shared, totalDistance, maxSharedLength, directionRetention);
                    addEchoReturn(next.point, totalDistance, pathReflectivity);
                }
            }

            // A reflection only reaches the listener if its last bounce can see them.
            //
            // This gate used to be absent, and that was a real leak: a ray that bounced
            // inside a sealed room and then terminated in the wall facing the listener
            // still deposited reverb energy, so a source behind a solid wall sent ~50-60%
            // of an unoccluded path's reverb to the listener even though its direct sound
            // was cut to 0.549. Measured through a 2-block wall with no opening:
            //   occl 2.00  directGain 0.549  reverb sends 0.503 0.503 0.503
            // The repeat was audible exactly where the direct sound was muffled, which is
            // the "sometimes the sound leaks out when the repeat plays" report.
            //
            // Echo already required a visible return; the reverb bands did not. Gating them
            // is the same rule, and it stays cheap because the visibility test for this
            // bounce has already been performed above.
            if (!lastReturnVisible) continue;
            if (totalDistance < c.reverbAttenuationDistance) continue;
            // Legacy scales the band position by surface reflectivity, so two identical
            // paths with different materials land in different bands - arrival time does
            // not depend on how much energy a wall returns. Realistic drops that coupling
            // and keeps only the geometry term. (Deliberately NOT totalDistance/343 here:
            // this value selects one of four distance bands, not a delay in seconds, so
            // feeding it real seconds would collapse every reflection into band 0 and
            // erase the tail.)
            const float delay = static_cast<float>(std::max(totalDistance, 0.0) * 0.12 *
                (realistic ? 1.0f : reflectivity));
            const float cross0 = 1.0f - clamp01(std::abs(delay - 0.0f));
            const float cross1 = 1.0f - clamp01(std::abs(delay - 1.0f));
            const float cross2 = 1.0f - clamp01(std::abs(delay - 2.0f));
            const float cross3 = clamp01(delay - 2.0f);
            sendGain[0] += cross0 * energyToPlayer * 6.4 * reciprocalTotal;
            sendGain[1] += cross1 * energyToPlayer * 12.8 * reciprocalTotal;
            sendGain[2] += cross2 * energyToPlayer * 12.8 * reciprocalTotal;
            sendGain[3] += cross3 * energyToPlayer * 12.8 * reciprocalTotal;
            if (!next.hit) break;
        }
    }

    for (std::uint32_t j = 0; j < bounces; ++j) {
        bounceReflectivity[j] /= rays;
        if (j < out.bounceReflectivity.size()) {
            out.bounceReflectivity[j] = static_cast<float>(bounceReflectivity[j]);
        }
    }

    out.sharedAirspaceCount = directions.shared;
    const double sharedAirspace = directions.shared * 64.0 * reciprocalTotal;
    const std::array<double, 4> divisors{20.0, 15.0, 10.0, 10.0};
    std::array<double, 4> cutoff{};
    for (std::size_t i = 0; i < 4; ++i) {
        const double weight = std::clamp(sharedAirspace / divisors[i], 0.0, 1.0);
        cutoff[i] = std::exp(-occlusion * absorption) * (1.0 - weight) + weight;
    }

    Vec3 redirected{};
    const bool directionAllowed = c.soundDirectionEvaluation &&
        (occlusion > 0.0 || !c.redirectNonOccludedSounds) && !in.voiceChat;
    if (directionAllowed && directions.position(in.source, in.listener, redirected)) {
        out.redirected = true;
        out.effectiveSource = redirected;
    }

    const double averageShared = (std::clamp(sharedAirspace / 20.0, 0.0, 1.0) +
                                  std::clamp(sharedAirspace / 15.0, 0.0, 1.0) +
                                  2.0 * std::clamp(sharedAirspace / 10.0, 0.0, 1.0)) * 0.25;
    directCutoff = std::max(static_cast<float>(std::sqrt(averageShared) * 0.2), directCutoff);
    // The dedicated Occlusion Volume control is applied only in proportion to
    // actual wall obstruction, so clear-path sounds retain their original gain.
    const float blockedAmount = c.soundOcclusion
        ? clamp01(1.0f - wallCutoff) : 0.0f;
    const float occlusionVolumeScale =
        1.0f - blockedAmount * (1.0f - c.occlusionVolume);
    // `directCutoff` is a high-frequency filter setting, not broadband transmission.
    // Raising it to 0.1 made a fully solid block almost transparent at the source level:
    // with the default absorption, one block yields cutoff 0.050 but gain 0.741 (-2.6 dB).
    // Model the broadband wall transmission from the accumulated material obstruction
    // instead. At the default scale, one full block is -17.4 dB and two are -34.7 dB;
    // a half-block aperture remains audible at -8.7 dB. Keep underwater loudness at its
    // previous mild level change; underwater filtering is separate from wall transmission.
    const float wallTransmission = wallTransmissionGain(occlusion, c.blockAbsorption);
    const float underwaterGain = (in.listenerUnderwater || sourceUnderwater)
        ? static_cast<float>(std::pow(std::max(0.0f, 1.0f - c.underwaterFilter), 0.1))
        : 1.0f;
    const float directGain = in.directGainScale * occlusionVolumeScale *
        wallTransmission * underwaterGain;

    if (bounces > 1) sendGain[1] *= bounceReflectivity[1];
    if (bounces > 2) sendGain[2] *= std::pow(bounceReflectivity[2], 3.0);
    if (bounces > 3) sendGain[3] *= std::pow(bounceReflectivity[3], 4.0);
    sendGain[0] = std::clamp(sendGain[0], 0.0, 1.0);
    sendGain[1] = std::clamp(sendGain[1], 0.0, 1.0);
    sendGain[2] = std::clamp(sendGain[2] * 1.05 - 0.05, 0.0, 1.0);
    sendGain[3] = std::clamp(sendGain[3] * 1.05 - 0.05, 0.0, 1.0);
    for (std::size_t i = 0; i < 4; ++i) {
        sendGain[i] *= std::pow(std::clamp(cutoff[i], 0.0, 1.0), 0.1);
    }

    const double distance = (in.listener - out.effectiveSource).length();
    const double denom = std::max(1.0e-6, static_cast<double>(in.sourceMaxDistance) * c.reverbDistance);
    // Legacy: linear ramp to the processing distance. Realistic: pressure falls as 1/r
    // from a 4 m reference, so a distant source's returns fade the way they do in air
    // instead of holding level and then cutting off.
    const float distanceMultiplier = realistic
        ? static_cast<float>(std::clamp(4.0 / std::max(distance, 4.0), 0.0, 1.0))
        : static_cast<float>(1.0 - std::min(distance / denom, 1.0));
    // Realistic: air absorbs high frequencies far faster than low ones (ISO 9613-1 at
    // 20 C / 50 % RH, per band). Legacy applies one broadband factor to everything.
    double airGain[4] = {1.0, 1.0, 1.0, 1.0};
    if (realistic) {
        constexpr double kAlphaDbPerMetre[4] = {0.0009, 0.0037, 0.0332, 0.0917};
        for (std::size_t i = 0; i < 4; ++i) {
            airGain[i] = std::pow(10.0, -(kAlphaDbPerMetre[i] * distance *
                                          static_cast<double>(c.airAbsorption)) / 20.0);
        }
    }
    // Realistic: a wall stops highs harder than lows, so each band keeps its own
    // exponent instead of sharing the broadband cutoff.
    constexpr double kOcclusionBandWeight[4] = {0.55, 0.75, 1.0, 1.3};
    for (std::size_t i = 0; i < 4; ++i) {
        const double bandCutoff = std::clamp(cutoff[i], 0.0, 1.0);
        const double weighted = realistic
            ? std::pow(bandCutoff, kOcclusionBandWeight[i]) : bandCutoff;
        out.sendGain[i] = static_cast<float>(sendGain[i]) * distanceMultiplier;
        out.sendCutoff[i] = static_cast<float>(std::clamp(weighted * airGain[i], 0.0, 1.0));
        if (in.listenerUnderwater || sourceUnderwater) out.sendCutoff[i] *= 0.4f;
    }
    if (realistic) {
        // Direct path gets the same two effects, weighted for the 2-4 kHz region where
        // "behind a wall" and "far away" are actually heard.
        directCutoff = std::clamp(static_cast<float>(
            std::pow(static_cast<double>(std::clamp(directCutoff, 0.0f, 1.0f)), 1.25) *
            airGain[2]), 0.0f, 1.0f);
    }
    out.directCutoff = std::clamp(directCutoff, 0.0f, 1.0f);
    out.directGain = directGain;
    out.airAbsorption = c.airAbsorption;
    out.echoEnergy = static_cast<float>(std::clamp(echoEnergy, 0.0, 1.0));
    if (echoEnergy > 0.0005 && !in.listenerUnderwater && !sourceUnderwater) {
        const double weightedDelay = echoDelayWeighted / echoEnergy;
        const double meanReflectivity = echoReflectivityWeighted / echoEnergy;
        out.echoDelay = static_cast<float>(std::clamp(weightedDelay, 0.020, 0.207));
        out.echoLrDelay = std::clamp(out.echoDelay * 0.78f, 0.015f, 0.404f);
        out.echoDamping = 0.65f;
        out.echoFeedback = static_cast<float>(std::clamp(0.06 + meanReflectivity * 0.18,
                                                         0.06, 0.18));
        out.echoSpread = -0.35f;
        const float measuredSend = static_cast<float>(0.035 + std::sqrt(echoEnergy) * 0.20);
        out.echoSendGain = std::clamp(measuredSend * distanceMultiplier, 0.0f, 0.18f);
        if (out.echoSendGain > 0.0f)
            out.echoWetDb = 20.0f * std::log10(out.echoSendGain);
    }
    return out;
}

DirectOcclusionResult AcousticEvaluator::evaluateDirectOcclusion(
    const IBlockWorld& world, const SoundPhysicsConfig& rawConfig,
    const SoundInput& in, OcclusionModeFlags modes) noexcept {
    DirectOcclusionResult out{};
    const SoundPhysicsConfig c = validated(rawConfig);
    if (!c.enabled || in.relative) return out;
    if (in.ambient && !c.evaluateAmbientSounds) return out;
    if (!std::isfinite(in.source.x) || !std::isfinite(in.source.y) ||
        !std::isfinite(in.source.z) || !std::isfinite(in.listener.x) ||
        !std::isfinite(in.listener.y) || !std::isfinite(in.listener.z)) {
        return out;
    }

    const double maxDistance =
        std::min(static_cast<double>(in.sourceMaxDistance), c.maxSoundProcessingDistance) *
        c.soundDistanceAllowance;
    const Vec3 delta = in.listener - in.source;
    const double distSq = delta.lengthSquared();
    if (distSq >= maxDistance * maxDistance) return out;

    const bool sourceUnderwater = world.acousticsAt(containing(in.source)).fluid;
    const bool submerged = in.listenerUnderwater || sourceUnderwater;

    out.evaluated = true;
    const bool needTrace = modes.soundOcclusionEnabled() || modes.lowpassEnabled() ||
                           (modes.volumeEnabled() && c.occlusionVolume < 0.9999f);
    if (!needTrace) {
        if (submerged) {
            out.directCutoff = clamp01(1.0f - c.underwaterFilter);
            out.lowpassCutoff = out.directCutoff;
        }
        out.directGain = std::clamp(in.directGainScale, 0.0f, 1.0f);
        return out;
    }

    if (!world.queriesAvailable()) {
        // Never convert an unavailable live-world query into an unobstructed source.
        // This is intentionally conservative until the game-thread query recovers.
        out.occlusion = c.maxOcclusion;
        out.wallCutoff = 0.0f;
        out.lowpassCutoff = 0.01025f;
        out.directCutoff = modes.lowpassEnabled() ? out.lowpassCutoff : 1.0f;
        out.directGain = 0.0f;
        return out;
    }

    // Co-located player self-sounds have no intervening world wall. Otherwise trace
    // the centerline first. Offset rays may model edge diffraction, but must not erase
    // a blocked centerline merely because one ray slips around a corner.
    double occlusion = 0.0;
    if (distSq > 0.30) {
        const BlockPos listenerCell = containing(in.listener);
        auto traceOne = [&](Vec3 from, Vec3 to) noexcept -> double {
            double accumulated = 0.0;
            Vec3 origin = from;
            BlockPos last = containing(from);
            const Vec3 rayStep = (to - from).normalized() * 1.0e-4;
            for (std::uint32_t i = 0; i < c.maxOcclusionRays; ++i) {
                if ((to - origin).lengthSquared() <= 1.0e-6) break;
                const Vec3 segmentFrom = origin;
                const RayHit hit = world.raycast(segmentFrom, to, &last);
                ++out.rayCount;
                if (!hit.hit) break;
                const MaterialAcoustics profile =
                    world.acousticsAtRayHit(hit.block, segmentFrom, to);
                last = hit.block;
                origin = hit.point + rayStep;
                const bool isListenerCell =
                    hit.block.x == listenerCell.x && hit.block.y == listenerCell.y &&
                    hit.block.z == listenerCell.z &&
                    (to - hit.point).lengthSquared() <= 1.25;
                if (isListenerCell) continue;
                float material = std::max(0.0f, profile.absorption);
                if (!world.sturdyFace(hit.block, hit.normal) && !profile.sealed) {
                    material *= c.nonFullBlockOcclusionFactor;
                }
                accumulated += material;
                if (accumulated > c.maxOcclusion) break;
            }
            return accumulated;
        };

        const double primary = traceOne(in.source, in.listener);
        if (c.strictOcclusion || primary <= 1.0e-6) {
            occlusion = std::min(primary, static_cast<double>(c.maxOcclusion));
        } else {
            double variation = c.occlusionVariation;
            if (in.blockCategory) variation = std::max(variation, 0.49);
            double best = primary;
            if (variation > 0.0) {
                // Phase 3 adaptive ray counts: candidate offsets are tested
                // in the original nested order (x, then y, then z), but the
                // scan stops as soon as an offset proves a fully clear side
                // path - occlusion is non-negative and the aperture branch
                // below only distinguishes best <= 1e-6, so the remaining
                // offsets cannot change the result. Exact value, fewer casts.
                for (int i = 0; i < 8; ++i) {
                    const int x = ((i >> 2) & 1) ? 1 : -1;
                    const int y = ((i >> 1) & 1) ? 1 : -1;
                    const int z = (i & 1) ? 1 : -1;
                    const Vec3 offset{variation * x, variation * y, variation * z};
                    best = std::min(best, traceOne(in.source + offset, in.listener + offset));
                    if (best <= 1.0e-6) break;
                }
            }
            // A clear side path means the wall has an opening; it does not make the
            // obstructed centerline fully transparent. Keep a bounded aperture loss.
            occlusion = best <= 1.0e-6
                ? std::min(primary, static_cast<double>(c.maxOcclusion)) * kApertureFraction
                : std::min(best, static_cast<double>(c.maxOcclusion));
        }
    }

    // Staged conservative integration: a complete thickness estimate may only
    // increase obstruction on an already-blocked centerline. It never creates a
    // new wet path or makes a blocked source louder. If the probe cannot finish
    // within sixteen additional casts (Phase 2: up to 16-block-thick terrain
    // instead of 8; charges the shared SourceRayBudget like every other cast,
    // and a starved source is deferred whole), retain the existing occlusion
    // unchanged. The opt-in is internal and remains false in normal launcher
    // configurations.
    if (c.experimentalPermeation && occlusion > 1.0e-6) {
        const auto permeation = measureVoxelPermeation(world, in.source, in.listener, 16);
        out.rayCount += permeation.casts;
        if (permeation.complete && std::isfinite(permeation.weightedDistance)) {
            occlusion = std::max(occlusion, std::min(permeation.weightedDistance,
                                                      static_cast<double>(c.maxOcclusion)));
        }
    }

    out.occlusion = occlusion;
    const double blockAbs = std::clamp(static_cast<double>(c.blockAbsorption), 0.1, 4.0);
    const double absorption = blockAbs * 3.0;
    const float wallCutoff =
        (occlusion <= 1.0e-6) ? 1.0f : clamp01(static_cast<float>(std::exp(-occlusion * absorption)));
    out.wallCutoff = wallCutoff;

    // Perceptual wall lowpass curve (normalized to 20 kHz):
    //   0 walls -> 20000 Hz (1.0, exact bypass)
    //   0.25    -> ~6850 Hz (glass / leaves / thin obstacle)
    //   0.50    -> ~2840 Hz (doorway edge diffraction)
    //   1 wall  -> ~1045 Hz (warm next-room muffling, ~-19.5 dB at 5 kHz)
    //   2 walls ->  ~460 Hz (floor/ceiling or double wall)
    //   3 walls ->  ~295 Hz (thick masonry/stone)
    //   5+ walls->  ~218 Hz (deep cave subterranean rumble)
    float lowpassNorm = 1.0f;
    if (occlusion > 1.0e-6) {
        const double eff = occlusion * blockAbs;
        const double fcHz =
            205.0 + 2120.0 * std::exp(-1.06 * eff) + 17675.0 * std::exp(-5.05 * eff);
        lowpassNorm = static_cast<float>(std::clamp(fcHz / 20000.0, 0.01025, 1.0));
    }
    out.lowpassCutoff = lowpassNorm;

    float directCutoff = modes.lowpassEnabled() ? lowpassNorm : 1.0f;
    if (submerged) {
        directCutoff *= clamp01(1.0f - c.underwaterFilter);
    }
    out.directCutoff = clamp01(directCutoff);

    // 1. Sound Occlusion: accumulated material transmission, shared with the full evaluator.
    const float soundOccGain = modes.soundOcclusionEnabled()
        ? wallTransmissionGain(occlusion, blockAbs) : 1.0f;

    // 2. Occlusion Volume: independent EFX module scaling obstructed direct loudness
    //    down toward c.occlusionVolume (0.35 in-game preset, 0.0 full mute, 1.0 off)
    //    while leaving clear-path audio at exact unity.
    float volumeGain = 1.0f;
    if (modes.volumeEnabled() && occlusion > 1.0e-6) {
        const float blockedAmount = clamp01(1.0f - wallCutoff);
        volumeGain = 1.0f - blockedAmount * (1.0f - c.occlusionVolume);
    }

    out.directGain = std::clamp(in.directGainScale * soundOccGain * volumeGain, 0.0f, 1.0f);
    return out;
}

} // namespace sprbedrock::spr
