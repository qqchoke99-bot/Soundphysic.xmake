#include "spr/AcousticEvaluator.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace sprbedrock::spr {
namespace {
constexpr float kPhi = 1.618033988F;
constexpr double kRayDistance = 256.0;
constexpr double kEpsilon = 1.0e-9;

BlockPos containing(Vec3 p) noexcept {
    return {static_cast<int>(std::floor(p.x)), static_cast<int>(std::floor(p.y)),
            static_cast<int>(std::floor(p.z))};
}

Vec3 reflect(Vec3 dir, Vec3 normal) noexcept {
    return dir - normal * (2.0 * dir.dot(normal));
}

float clamp01(float v) noexcept { return std::clamp(v, 0.0f, 1.0f); }

// Upstream runOcclusion: continue tracing from each collision and ignore the
// just-hit voxel so shape-boundary hits cannot immediately hit the same block.
double runOcclusion(const IBlockWorld& world, const SoundPhysicsConfig& c,
                    Vec3 from, Vec3 to, AcousticResult& result) noexcept {
    double accumulated = 0.0;
    Vec3 origin = from;
    BlockPos last = containing(from);
    for (std::uint32_t i = 0; i < c.maxOcclusionRays; ++i) {
        const RayHit hit = world.raycast(origin, to, &last);
        ++result.occlusionRayCount;
        if (!hit.hit) break;
        ++result.blockHitCount;
        last = hit.block;
        origin = hit.point;
        float material = std::max(0.0f, world.occlusion(hit.block));
        if (!world.sturdyFace(hit.block, hit.normal)) {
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
    return std::min(best, static_cast<double>(c.maxOcclusion));
}

bool sharesAirspace(const IBlockWorld& world, Vec3 from, Vec3 to,
                    Vec3& direction, AcousticResult& result) noexcept {
    const RayHit hit = world.raycast(from, to, nullptr);
    ++result.environmentRayCount;
    if (hit.hit) return false;
    direction = from - to;
    return true;
}

struct DirectionAccumulator {
    Vec3 direct{};
    bool hasDirect = false;
    Vec3 weighted{};
    std::uint32_t shared = 0;

    void addDirect(Vec3 d) noexcept { direct = d; hasDirect = true; }
    void addShared(Vec3 direction, double pathLength, double maximumLength) noexcept {
        const double length = pathLength + direction.length();
        if (length <= 0.0 || length > maximumLength) return;
        ++shared;
        weighted = weighted + direction.normalized() * (1.0 / (length * length));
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
    const bool sourceUnderwater = world.water(containing(in.source));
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

        double totalDistance = (hit.point - in.source).length();
        BlockPos lastBlock = hit.block;
        Vec3 lastHit = hit.point;
        Vec3 lastNormal = hit.normal;
        Vec3 lastDirection = direction;
        Vec3 shared{};
        const bool firstReturnVisible = sharesAirspace(
            world, hit.point + hit.normal * 0.001, in.listener, shared, out);
        if (firstReturnVisible) {
            directions.addShared(shared, totalDistance, maxSharedLength);
            addEchoReturn(hit.point, totalDistance,
                          std::max(0.0, static_cast<double>(world.reflectivity(hit.block))));
        }
        double pathReflectivity = std::clamp(
            static_cast<double>(world.reflectivity(hit.block)), 0.0, 1.0);

        for (std::uint32_t j = 0; j < bounces; ++j) {
            const Vec3 nextDirection = reflect(lastDirection, lastNormal).normalized();
            const Vec3 nextStart = lastHit;
            const Vec3 nextEnd = nextStart + nextDirection * kRayDistance;
            const RayHit next = world.raycast(nextStart, nextEnd, &lastBlock);
            ++out.environmentRayCount;
            const float reflectivity = std::max(0.0f, world.reflectivity(lastBlock));
            const float energyToPlayer = 0.25f * (reflectivity * 0.75f + 0.25f);

            if (!next.hit) {
                totalDistance += (lastHit - in.listener).length();
            } else {
                ++out.blockHitCount;
                totalDistance += (next.point - lastHit).length();
                bounceReflectivity[j] += reflectivity;
                pathReflectivity *= std::clamp(
                    static_cast<double>(world.reflectivity(next.block)), 0.0, 1.0);
                lastHit = next.point;
                lastNormal = next.normal;
                lastDirection = nextDirection;
                lastBlock = next.block;
                const bool returnVisible = sharesAirspace(
                    world, next.point + next.normal * 0.001, in.listener, shared, out);
                if (returnVisible) {
                    directions.addShared(shared, totalDistance, maxSharedLength);
                    addEchoReturn(next.point, totalDistance, pathReflectivity);
                }
            }

            if (totalDistance < c.reverbAttenuationDistance) continue;
            const float delay = static_cast<float>(std::max(totalDistance, 0.0) *
                                                   0.12 * reflectivity);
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
    const float directGain = in.directGainScale * occlusionVolumeScale *
        static_cast<float>(std::pow(std::max(0.0f, directCutoff), 0.1));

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
    const float distanceMultiplier = static_cast<float>(1.0 - std::min(distance / denom, 1.0));
    for (std::size_t i = 0; i < 4; ++i) {
        out.sendGain[i] = static_cast<float>(sendGain[i]) * distanceMultiplier;
        out.sendCutoff[i] = static_cast<float>(std::clamp(cutoff[i], 0.0, 1.0));
        if (in.listenerUnderwater || sourceUnderwater) out.sendCutoff[i] *= 0.4f;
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

} // namespace sprbedrock::spr
