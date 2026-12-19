#pragma once

// ISO 9613-1:1993 atmospheric absorption for the direct sound path.
//
// WHAT THIS IS
//
// Real air is not transparent: oxygen and nitrogen molecules absorb sound
// through vibrational relaxation, and the loss grows steeply with frequency.
// A voice 48 m away is not just quieter than a voice 4 m away - it is
// duller, because the 8 kHz region has lost ~5 dB to the air itself while
// 500 Hz has lost almost nothing. SPZR previously had no distance-dependent
// spectral loss on the direct path at all (the master loopback dry path is
// bit-exact), so distant sounds stayed artificially crisp.
//
// The formulas below are ISO 9613-1:1993 equations (3)-(5) (Sutherland-Bass
// relaxation model), verified against the standard's Table 1:
//
//   20 C / 50 % RH   1 kHz  -> 4.665 dB/km   (Table 1: 4.66)
//   20 C / 50 % RH   8 kHz  -> 105.3 dB/km   (Table 1: 105.3)
//   20 C / 50 % RH   10 kHz -> 158.8 dB/km   (Table 1: 159)
//   10 C / 70 % RH   1 kHz  -> 3.658 dB/km   (Table 1: 3.66)
//
// Humidity enters as the molar concentration h = RH_percent * p_sat / p_a
// (ISO clause 6.4). The non-monotonic humidity dependence of the relaxation
// frequencies is reproduced exactly, so callers may vary temperature and
// humidity later (e.g. biome weather) without touching this file.
//
// HOW IT IS RENDERED
//
// A single 2-pole lowpass cannot follow the full ISO curve, so
// `airAbsorptionCutoff` solves for the cutoff whose Butterworth response
// reproduces the exact ISO loss at 8 kHz - the region where air absorption
// is both physically significant and perceptually audible as "distance
// dulling". Below 8 kHz the filter under-attenuates slightly, above it
// over-attenuates slightly; both errors stay under a few dB over the
// distances that matter in play (16-192 m).

#include <algorithm>
#include <cmath>

namespace sprbedrock::spr {

// Pure-tone atmospheric attenuation coefficient, dB/m.
//
// frequencyHz  : pure tone frequency (clamped to 20 Hz .. 20 kHz).
// temperatureC : ambient dry-bulb temperature (clamped to the ISO table
//                range -20 .. +50 C).
// relativeHumidityPercent : % RH over liquid water (clamped to 10 .. 100).
// pressureKpa  : ambient pressure (clamped to the ISO validity range).
inline double isoAirAbsorptionDbPerMeter(double frequencyHz,
                                         double temperatureC = 20.0,
                                         double relativeHumidityPercent = 50.0,
                                         double pressureKpa = 101.325) noexcept {
    if (!std::isfinite(frequencyHz)) return 0.0;
    const double f = std::clamp(frequencyHz, 20.0, 20000.0);
    const double t = std::isfinite(temperatureC)
        ? std::clamp(temperatureC, -20.0, 50.0) : 20.0;
    const double rh = std::isfinite(relativeHumidityPercent)
        ? std::clamp(relativeHumidityPercent, 10.0, 100.0) : 50.0;
    const double p = std::isfinite(pressureKpa)
        ? std::clamp(pressureKpa, 1.0, 200.0) : 101.325;

    constexpr double kRefTemperatureK = 293.15;  // T0, ISO 4.2
    constexpr double kRefPressureKpa = 101.325;  // pr, ISO 4.2
    constexpr double kTriplePointK = 273.16;     // T01, ISO annex B

    const double tempK = t + 273.15;
    if (!(tempK > 1.0)) return 0.0;

    // Saturation vapour pressure, ISO annex B eq. (B.1).
    const double pSat = kRefPressureKpa *
        std::pow(10.0, -6.8346 * std::pow(kTriplePointK / tempK, 1.261) + 4.6151);
    // Molar water-vapour concentration, percent (ISO clause 6.4).
    const double h = rh * pSat / p;

    // Oxygen / nitrogen relaxation frequencies, ISO eq. (3) and (4).
    const double fRO = (p / kRefPressureKpa) *
        (24.0 + 4.04e4 * h * (0.02 + h) / (0.391 + h));
    const double tempRatio = tempK / kRefTemperatureK;
    const double fRN = (p / kRefPressureKpa) * std::pow(tempRatio, -0.5) *
        (9.0 + 280.0 * h *
         std::exp(-4.170 * (std::pow(tempRatio, -1.0 / 3.0) - 1.0)));
    if (!(fRO > 0.0) || !(fRN > 0.0)) return 0.0;

    // ISO eq. (5): classical/rotational term + O2 + N2 relaxation terms.
    const double f2 = f * f;
    const double bracket =
        1.84e-11 * (kRefPressureKpa / p) * std::sqrt(tempRatio) +
        std::pow(tempRatio, -2.5) * (
            0.01275 * std::exp(-2239.1 / tempK) * fRO / (fRO * fRO + f2) +
            0.1068 * std::exp(-3352.0 / tempK) * fRN / (fRN * fRN + f2));
    const double alpha = 8.686 * f2 * bracket;
    return std::isfinite(alpha) && alpha > 0.0 ? alpha : 0.0;
}

// Reference frequency where the rendered lowpass matches the ISO curve.
inline constexpr double kAirAbsorptionReferenceHz = 8000.0;

// Per-channel lowpass cutoff (normalized: 1.0 = wide open, matching the
// FmodSourceOcclusion DSP's cutoffNorm -> Hz mapping of x * 20000) that
// reproduces `isoAirAbsorptionDbPerMeter(kAirAbsorptionReferenceHz) * d`
// through a 2-pole Butterworth response.
//
// Returns 1.0 (no filtering) for zero, negative, non-finite or negligible
// distances, and floors at 0.05 (1 kHz) so extreme ranges cannot turn a
// distant source into a bass-only blob before FMOD's own distance
// attenuation has already silenced it.
inline float airAbsorptionCutoff(float distanceMeters,
                                 double temperatureC = 20.0,
                                 double relativeHumidityPercent = 50.0) noexcept {
    if (!std::isfinite(distanceMeters) || !(distanceMeters > 0.0f)) return 1.0f;
    const double d = std::min(static_cast<double>(distanceMeters), 1000.0);
    const double lossDb =
        isoAirAbsorptionDbPerMeter(kAirAbsorptionReferenceHz,
                                  temperatureC, relativeHumidityPercent) * d;
    if (!(lossDb > 1.0e-4)) return 1.0f;
    // 2-pole Butterworth: loss = 10*log10(1 + (f/fc)^4)  =>  solve for fc.
    const double ratio = std::pow(10.0, lossDb / 10.0) - 1.0;
    if (!(ratio > 0.0)) return 1.0f;
    const double fc = kAirAbsorptionReferenceHz / std::pow(ratio, 0.25);
    if (!std::isfinite(fc)) return 1.0f;
    const double norm = fc / 20000.0;
    return static_cast<float>(std::clamp(norm, 0.05, 1.0));
}

// Linear HF gain (0..1) for sound that travelled `pathMeters` through air,
// evaluated at 6 kHz - the band where port-chamber / far-field returns lose
// their airiness first. Used by the RT Audio port chamber so a connected
// space 50 m away arrives ~3 dB darker than one 5 m away, purely from ISO
// air absorption over the measured port distance. Floored at 0.45 so an
// extreme distance cannot mute the cue outright.
inline float isoPathGainHf(float pathMeters,
                           double temperatureC = 20.0,
                           double relativeHumidityPercent = 50.0) noexcept {
    if (!std::isfinite(pathMeters) || !(pathMeters > 0.0f)) return 1.0f;
    const double metres = std::min(static_cast<double>(pathMeters), 200.0);
    const double lossDb = isoAirAbsorptionDbPerMeter(
        6000.0, temperatureC, relativeHumidityPercent) * metres;
    if (!(lossDb > 1.0e-4)) return 1.0f;
    const double gain = std::pow(10.0, -lossDb / 20.0);
    if (!std::isfinite(gain)) return 1.0f;
    return static_cast<float>(std::clamp(gain, 0.45, 1.0));
}

} // namespace sprbedrock::spr
