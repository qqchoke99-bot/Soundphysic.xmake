#include "spr/SppRoomMeasurement.hpp"

#include <cassert>
#include <cmath>

using namespace sprbedrock::spr;

namespace {

// Axis-aligned box world: rays from inside exit through the nearest face,
// and any path with its endpoint inside the box is clear. Lets the SPP probe
// be exercised with controlled specular vs diffuse boundaries and no
// platform adapter.
struct BoxWorld final : IBlockWorld {
    double half = 12.0;
    bool diffuseWalls = false;
    bool queriesAvailable() const noexcept override { return true; }

    RayHit raycast(Vec3 from, Vec3 to, const BlockPos*) const noexcept override {
        const double o[3] = {from.x, from.y, from.z};
        const double d[3] = {to.x - from.x, to.y - from.y, to.z - from.z};
        double bestFraction = 2.0;  // >1 means the endpoint is inside
        int bestAxis = -1;
        double bestSign = 0.0;
        for (int a = 0; a < 3; ++a) {
            if (std::abs(d[a]) < 1.0e-12) continue;
            const double sign = d[a] > 0.0 ? 1.0 : -1.0;
            const double fraction = (half * sign - o[a]) / d[a];
            if (fraction > 1.0e-9 && fraction < bestFraction) {
                bestFraction = fraction;
                bestAxis = a;
                bestSign = sign;
            }
        }
        if (bestAxis < 0 || bestFraction > 1.0) return {};
        RayHit hit;
        hit.hit = true;
        hit.point = Vec3{static_cast<float>(o[0] + d[0] * bestFraction),
                         static_cast<float>(o[1] + d[1] * bestFraction),
                         static_cast<float>(o[2] + d[2] * bestFraction)};
        Vec3 normal{};
        if (bestAxis == 0) normal.x = static_cast<float>(-bestSign);
        else if (bestAxis == 1) normal.y = static_cast<float>(-bestSign);
        else normal.z = static_cast<float>(-bestSign);
        hit.normal = normal;
        hit.block = BlockPos{};
        return hit;
    }

    MaterialAcoustics acousticsAt(BlockPos) const noexcept override {
        MaterialAcoustics m{};
        m.reflectivity = 1.0f;
        m.absorption = 1.0f;
        m.diffuse = diffuseWalls;
        return m;
    }
    float occlusion(BlockPos) const noexcept override { return 1.0f; }
    float reflectivity(BlockPos) const noexcept override { return 1.0f; }
    bool sturdyFace(BlockPos, Vec3) const noexcept override { return true; }
    bool water(BlockPos) const noexcept override { return false; }
};

} // namespace

int main() {
    // --- scatterReflection unit behaviour -------------------------------
    const Vec3 normal{0.0f, 1.0f, 0.0f};
    const Vec3 headOn{0.0f, -1.0f, 0.0f};
    // amount 0 is the exact specular path (pre-feature behaviour).
    const Vec3 identity = detail::scatterReflection(headOn, normal, 7u, 0.0f);
    assert(identity.x == headOn.x && identity.y == headOn.y &&
           identity.z == headOn.z);
    // Deterministic: the same (ray, bounce) key always scatters the same way,
    // so repeated 500 ms probe runs cannot shimmer.
    const Vec3 a = detail::scatterReflection(headOn, normal, 12345u, 0.85f);
    const Vec3 b = detail::scatterReflection(headOn, normal, 12345u, 0.85f);
    assert(a.x == b.x && a.y == b.y && a.z == b.z);
    // Normalized, and always leaving the surface (positive normal component).
    assert(std::abs(a.length() - 1.0f) < 1.0e-4f);
    assert(a.y > 0.0f);
    // Different keys explore the hemisphere rather than pinning one direction.
    bool varied = false;
    for (std::uint32_t k = 1; k <= 8; ++k) {
        const Vec3 s = detail::scatterReflection(headOn, normal, k, 0.85f);
        assert(std::abs(s.length() - 1.0f) < 1.0e-4f && s.y > 0.0f);
        if (std::abs(s.x - a.x) > 1.0e-3f || std::abs(s.z - a.z) > 1.0e-3f)
            varied = true;
    }
    assert(varied);

    // --- end-to-end through measureSppRoom ------------------------------
    // Same sealed box, only the wall material flag differs. Specular walls
    // mirror every bounce back through the centre; diffuse walls scatter,
    // so the multi-bounce return paths (and with them the late arrival /
    // port statistics) must diverge while the measurement stays valid.
    RaycastMeasurement base;
    base.probe.valid = true;
    base.probe.enclosure = 1.0f;
    base.probe.meanAbsorption = 0.2f;

    BoxWorld specularWorld;
    specularWorld.diffuseWalls = false;
    const auto specular =
        measureSppRoom(specularWorld, Vec3{}, base, nullptr, 24);
    assert(specular.valid && specular.rays > 0 && specular.hits > 0);
    assert(specular.lateVisibility > 0.0f);
    assert(std::isfinite(specular.meanLateArrivalMeters) &&
           specular.meanLateArrivalMeters > 0.0f);
    // Phase 2 material spectra: mirror walls contribute no diffuse samples.
    assert(specular.diffuseFraction == 0.0f);

    BoxWorld diffuseWorld;
    diffuseWorld.diffuseWalls = true;
    const auto diffuse = measureSppRoom(diffuseWorld, Vec3{}, base, nullptr, 24);
    assert(diffuse.valid && diffuse.rays > 0 && diffuse.hits > 0);
    assert(diffuse.lateVisibility > 0.0f);
    assert(std::isfinite(diffuse.meanLateArrivalMeters) &&
           diffuse.meanLateArrivalMeters > 0.0f);
    assert(std::isfinite(diffuse.portDistanceMeters));
    // Every bounce surface in this world carries the diffuse flag, so the
    // measured fraction must be exactly full - this is the value the
    // reverb-band HF ladder consumes.
    assert(diffuse.diffuseFraction == 1.0f);

    // The scattered multi-bounce paths must not reproduce the mirror image:
    // in a 12 m box the specular bounce-2 return is a full crossing through
    // the centre, while scattered legs take off-axis chords.
    const bool lateDiverged =
        std::abs(diffuse.meanLateArrivalMeters - specular.meanLateArrivalMeters) >
        1.0f;
    const bool portDiverged =
        std::abs(diffuse.portDistanceMeters - specular.portDistanceMeters) > 1.0f;
    assert(lateDiverged || portDiverged);
    return 0;
}
