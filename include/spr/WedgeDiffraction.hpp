// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include <cmath>
#include <complex>

namespace sprbedrock::spr {

// Phase 3 physics: edge diffraction for corner paths. The geometric path
// search (CornerSoundPath) finds *that* sound gets around an edge; this
// header decides *how much* of it survives, using the Uniform Theory of
// Diffraction's Fresnel transition function in the standard engineering
// reduction (knife-edge-equivalent single edge, shadow side):
//
//   x = excess path / wavelength             (UTD transition argument)
//   B(x) = sqrt(pi/8)(1 - j) - C(sqrt x) + j S(sqrt x)
//   F(x) = 2j sqrt(x) e^{jx} B(x)           (UTD transition function)
//   G(x) = |F(x)| / (2 sqrt(pi x)) = |B(x)| / sqrt(pi)
//
// with C, S the Fresnel integrals (u^2 convention). G has the canonical
// limits: G(0) = 1/2 exactly - a receiver on the edge hears half the
// free-space amplitude, the classic -6 dB knife-edge value - and G decays
// like 1/sqrt(x) deep in shadow, shrinking further as frequency rises at a
// fixed detour (treble diffracts away first).
//
// Validation anchors: F(1) = 0.8095 + 0.2322j matches the published UTD
// reference 0.81 + 0.23j to three decimals; the small-x asymptote
// F(x) -> e^{j pi/4} sqrt(pi x) reproduces G(0) = 1/2 exactly; C(1) =
// 0.9045, S(1) = 0.3103 match the standard Fresnel table values.
//
// The corner path's broadband level is evaluated at 500 Hz (see
// kCornerDiffractionReferenceHz): a typical one-block detour (excess
// ~0.45-0.50 m) lands at G ~ 0.26, the same -11..-12 dB feel as the
// historical 0.30 * exp(-excess/12) voicing, while gaining real excess,
// distance and frequency dependence. Two-bend paths cascade one gain per
// edge. Fail-closed: invalid inputs return 0, never a boost.

inline constexpr float kCornerDiffractionReferenceHz = 500.0f;
inline constexpr double kDiffractionSoundSpeed = 343.0;
inline constexpr double kPi = 3.14159265358979323846;

namespace detail {

// int_0^inf cos(u^2) du = int_0^inf sin(u^2) du = sqrt(pi/2)/2.
inline constexpr double kFresnelInf = 0.6266570686577501;

// Fresnel integrals C(z) = int_0^z cos(u^2) du, S(z) = int_0^z sin(u^2) du.
// Taylor series for z <= 4 (converges with mild cancellation in double),
// asymptotic expansion through z^-5 beyond (junction mismatch < 1e-5, which
// is below any audible or asserted threshold).
inline void fresnelCS(double z, double& cOut, double& sOut) noexcept {
    if (z <= 4.0) {
        const double z2 = z * z;
        const double z4 = z2 * z2;
        double c = z;
        double termC = z;
        double s = z2 * z / 3.0;
        double termS = s;
        for (int n = 1; n < 64; ++n) {
            // termC(n) = termC(n-1) * -z^4 * (4n-3) / ((2n-1)(2n)(4n+1))
            termC *= -z4 * (4.0 * n - 3.0) /
                     ((2.0 * n - 1.0) * (2.0 * n) * (4.0 * n + 1.0));
            c += termC;
            // termS(n) = termS(n-1) * -z^4 * (4n-1) / ((2n)(2n+1)(4n+3))
            termS *= -z4 * (4.0 * n - 1.0) /
                     ((2.0 * n) * (2.0 * n + 1.0) * (4.0 * n + 3.0));
            s += termS;
            if (n > 4 && std::abs(termC) < 1.0e-16 * (std::abs(c) + 1.0e-300) &&
                std::abs(termS) < 1.0e-16 * (std::abs(s) + 1.0e-300)) {
                break;
            }
        }
        cOut = c;
        sOut = s;
        return;
    }
    const double z2 = z * z;
    const double z3 = z2 * z;
    const double z5 = z3 * z2;
    const double sn = std::sin(z2);
    const double cs = std::cos(z2);
    cOut = kFresnelInf + sn / (2.0 * z) - cs / (4.0 * z3) - 3.0 * sn / (8.0 * z5);
    sOut = kFresnelInf - cs / (2.0 * z) - sn / (4.0 * z3) + 3.0 * cs / (8.0 * z5);
}

// |B(x)| / sqrt(pi) - the shadow-side diffraction gain.
inline double edgeGainFromX(double x) noexcept {
    if (x == 0.0) return 0.5;
    double c = 0.0;
    double s = 0.0;
    fresnelCS(std::sqrt(x), c, s);
    const double br = kFresnelInf - c;
    const double bi = -kFresnelInf + s;
    return std::sqrt(br * br + bi * bi) / std::sqrt(kPi);
}

} // namespace detail

// UTD Fresnel transition function F(x) = 2j sqrt(x) e^{jx} B(x).
// Exposed for validation: F(1) ~ 0.81 + 0.23j is the published reference.
inline std::complex<double> utdTransitionF(double x) noexcept {
    if (!std::isfinite(x) || x <= 0.0) return {0.0, 0.0};
    double c = 0.0;
    double s = 0.0;
    const double sx = std::sqrt(x);
    detail::fresnelCS(sx, c, s);
    const double br = detail::kFresnelInf - c;
    const double bi = -detail::kFresnelInf + s;
    // A = 2j sqrt(x) e^{jx}
    const double ar = -2.0 * sx * std::sin(x);
    const double ai = 2.0 * sx * std::cos(x);
    return {ar * br - ai * bi, ar * bi + ai * br};
}

// One-edge diffraction gain for an excess path at a given wavelength.
// Returns 0 for invalid input (fail closed: a broken measurement can only
// make the corner path quieter, never louder).
inline double utdEdgeGain(double excessMeters, double wavelengthMeters) noexcept {
    if (!std::isfinite(excessMeters) || !std::isfinite(wavelengthMeters)) return 0.0;
    if (excessMeters < 0.0 || wavelengthMeters <= 0.0) return 0.0;
    return detail::edgeGainFromX(excessMeters / wavelengthMeters);
}

// One-edge diffraction gain at a concrete frequency (Hz).
inline float utdEdgeGainAt(float excessMeters, float frequencyHz) noexcept {
    if (!std::isfinite(excessMeters) || excessMeters < 0.0f) return 0.0f;
    if (!std::isfinite(frequencyHz) || frequencyHz <= 0.0f) return 0.0f;
    const double wavelength = kDiffractionSoundSpeed / static_cast<double>(frequencyHz);
    return static_cast<float>(utdEdgeGain(static_cast<double>(excessMeters), wavelength));
}

// Broadband corner-path level for a one-bend path: the UTD edge gain
// evaluated at the 500 Hz reference (the perceptual "body" of the sound;
// the treble side is shaped separately by CornerSoundPath::apertureCutoff).
inline float cornerTransmission(float excessMeters) noexcept {
    return utdEdgeGainAt(excessMeters, kCornerDiffractionReferenceHz);
}

// Two-bend cascade: one independent transition-function gain per edge, each
// measured against its own local virtual direct path.
inline float cornerTransmission2(float excessFirstEdge,
                                 float excessSecondEdge) noexcept {
    const float g1 = utdEdgeGainAt(excessFirstEdge, kCornerDiffractionReferenceHz);
    const float g2 = utdEdgeGainAt(excessSecondEdge, kCornerDiffractionReferenceHz);
    return g1 * g2;
}

} // namespace sprbedrock::spr
