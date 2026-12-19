#include "spr/AirAbsorption.hpp"

#include <cassert>
#include <cmath>

using namespace sprbedrock::spr;

int main() {
    // ISO 9613-1:1993 Table 1 at 20 C / 50 % RH: 1 kHz = 4.66 dB/km,
    // 8 kHz = 105.3 dB/km, 10 kHz = 159 dB/km (the standard's own values,
    // reproduced to well inside its stated +/-10 % accuracy).
    const double a1k = isoAirAbsorptionDbPerMeter(1000.0);
    assert(std::abs(a1k - 4.665e-3) < 4.665e-3 * 0.01);
    const double a8k = isoAirAbsorptionDbPerMeter(8000.0);
    assert(std::abs(a8k - 1.05291e-1) < 1.05291e-1 * 0.01);
    const double a10k = isoAirAbsorptionDbPerMeter(10000.0);
    assert(std::abs(a10k - 1.58839e-1) < 1.58839e-1 * 0.01);

    // Table 1 cell at 10 C / 70 % RH / 1 kHz = 3.66 dB/km: temperature and
    // humidity must actually flow through the relaxation terms.
    const double a10c = isoAirAbsorptionDbPerMeter(1000.0, 10.0, 70.0);
    assert(std::abs(a10c - 3.658e-3) < 3.658e-3 * 0.01);

    // Monotonic rise with frequency at reference conditions.
    assert(isoAirAbsorptionDbPerMeter(2000.0) > a1k);
    assert(a10k > a8k);

    // Degenerate inputs fail closed instead of producing garbage.
    assert(isoAirAbsorptionDbPerMeter(std::nan("")) == 0.0);
    assert(isoAirAbsorptionDbPerMeter(1000.0, std::nan(""), 50.0) > 0.0);

    // No distance, no muffling.
    assert(airAbsorptionCutoff(0.0f) == 1.0f);
    assert(airAbsorptionCutoff(-4.0f) == 1.0f);
    assert(airAbsorptionCutoff(std::nan("")) == 1.0f);

    // 48 m of reference air loses 5.05 dB at 8 kHz; the rendered 2-pole
    // lowpass must reproduce that loss (cutoff ~6.57 kHz -> 0.328 normalized).
    const float c48 = airAbsorptionCutoff(48.0f);
    assert(std::abs(c48 - 0.3284f) < 0.3284f * 0.05f);
    const float fc = c48 * 20000.0f;
    const float attenDb =
        10.0f * std::log10(1.0f + std::pow(8000.0f / fc, 4.0f));
    assert(std::abs(attenDb - 5.05f) < 0.15f);

    // Distance ordering: closer stays brighter, and the extreme-range floor
    // (1 kHz) cannot be undercut.
    const float c16 = airAbsorptionCutoff(16.0f);
    const float c96 = airAbsorptionCutoff(96.0f);
    assert(c16 > c48 && c48 > c96);
    assert(airAbsorptionCutoff(512.0f) == 0.05f);
    assert(airAbsorptionCutoff(1.0e6f) == 0.05f);

    // Phase 2: port-chamber path gain (6 kHz band). No path, no loss; loss
    // grows with distance; 50 m of reference air is ~3.1 dB -> ~0.70; the
    // extreme-distance floor keeps the cue audible.
    assert(isoPathGainHf(0.0f) == 1.0f);
    assert(isoPathGainHf(-4.0f) == 1.0f);
    assert(isoPathGainHf(std::nan("")) == 1.0f);
    const float g5 = isoPathGainHf(5.0f);
    const float g50 = isoPathGainHf(50.0f);
    const float g150 = isoPathGainHf(150.0f);
    assert(g5 > g50 && g50 > g150);
    assert(std::abs(g50 - 0.70f) < 0.03f);
    assert(g150 >= 0.45f && g150 < 0.60f);
    assert(isoPathGainHf(1.0e6f) == 0.45f);
    return 0;
}
