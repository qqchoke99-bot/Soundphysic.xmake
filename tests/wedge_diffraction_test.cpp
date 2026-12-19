#include "spr/WedgeDiffraction.hpp"

#include <cmath>
#include <cstdio>

using namespace sprbedrock::spr;

namespace {

bool near(double a, double b, double tol) { return std::abs(a - b) <= tol; }

} // namespace

int main() {
    bool ok = true;

    // UTD transition function anchor: the published reference value
    // F(1) ~ 0.81 + 0.23j (independent cross-check of the Fresnel
    // conventions used throughout this header).
    const auto f1 = utdTransitionF(1.0);
    ok = ok && near(f1.real(), 0.8095, 0.002) && near(f1.imag(), 0.2322, 0.002);

    // Canonical knife-edge limits: on-edge amplitude is exactly half of
    // free space (-6 dB), and the gain never exceeds it.
    ok = ok && near(utdEdgeGain(0.0, 0.343), 0.5, 1.0e-9);
    ok = ok && utdEdgeGain(-0.1, 0.343) == 0.0;      // invalid excess fails closed
    ok = ok && utdEdgeGain(0.5, 0.0) == 0.0;         // invalid wavelength fails closed
    ok = ok && utdEdgeGain(0.5, -1.0) == 0.0;
    ok = ok && utdTransitionF(-1.0) == std::complex<double>{0.0, 0.0};
    ok = ok && utdEdgeGainAt(std::nanf(""), 500.0f) == 0.0f;
    ok = ok && utdEdgeGainAt(0.5f, std::nanf("")) == 0.0f;
    ok = ok && utdEdgeGainAt(0.5f, 0.0f) == 0.0f;

    // Monotone Fresnel decay on a coarse grid (the exact curve carries a
    // sub-1e-4 ripple at the series/asymptotic junction, so the envelope is
    // asserted, not every step).
    const double xs[] = {0.05, 0.2, 1.0, 4.0, 16.0, 64.0, 200.0};
    double prev = 1.0e9;
    for (double x : xs) {
        const double g = utdEdgeGain(x, 1.0);
        ok = ok && g < prev && g <= 0.5;
        prev = g;
    }

    // Physical frequency ordering: at a fixed 0.5 m detour, low frequencies
    // diffract around the corner much better than high ones.
    const float g100 = utdEdgeGainAt(0.5f, 100.0f);
    const float g500 = utdEdgeGainAt(0.5f, 500.0f);
    const float g5k = utdEdgeGainAt(0.5f, 5000.0f);
    ok = ok && g100 > g500 && g500 > g5k && g5k > 0.0f;

    // Two-bend cascade is the product of the per-edge gains.
    const float one = cornerTransmission(0.5f);
    ok = ok && near(cornerTransmission2(0.5f, 0.3f),
                    static_cast<double>(one) * cornerTransmission(0.3f), 1.0e-6);

    // Reference-frequency behavior: the shipped-feeling one-block detour
    // (~0.47 m excess) stays inside the historical 0.30 voicing envelope.
    const float typical = cornerTransmission(0.47f);
    ok = ok && typical > 0.20f && typical < 0.31f;

    std::printf("wedge diffraction: %s (F(1)=%.4f%+.4fj, G(0.47m)=%.4f)\n",
                ok ? "PASS" : "FAIL", f1.real(), f1.imag(), typical);
    return ok ? 0 : 1;
}
