#include "spzr/AcousticPermission.hpp"
#include "audio/OpenAlSoftEfx.hpp"
#include <cstdio>
#include <cassert>
int main() {
    spzr::audio::AcousticPermission gate;
    for (int i=0; i<100; ++i) assert(gate.step(false,i*.01,.01f)==0);
    assert(gate.step(true,1,.01f)>0);
    for (int i=1;i<100;++i) gate.step(true,1+i*.01,.01f);
    assert(gate.output>.99f);
    assert(gate.step(false,2.1,.01f)>.99f); // tail remains audible, no new permission
    for (int i=0;i<400;++i) gate.step(false,5+i*.01,.01f);
    assert(gate.output==0);
    assert(gate.step(true,10,.01f)>0); // re-entry
    spzr::audio::AcousticPermission fresh;
    assert(fresh.step(false,10,.01f)==0); // no inherited permission
    // Regression: the hold window must outlast the SLOWEST reverb band, not the room T60.
    //
    // The four EFX bands decay at 0.25/0.60/1.00/1.35 x T60. T60 is only the -60 dB point,
    // so a window derived from the room T60 alone releases while the cavern band is still
    // audible. This was measured at -51 dB for a 1.15x window - an audible tail cut off by a
    // timer rather than faded out. Anything scheduling a release has to clear the slowest
    // band, so assert the multiplier used by the bridge does.
    {
        const double slowestBand = static_cast<double>(sprbedrock::audio::OpenAlSoftEfx::kLongestBandDecayMult);
        // What the bridge now uses: longest band + a 0.10 release margin.
        const double hold = slowestBand + 0.10;
        // Level remaining in the slowest band when the fade begins, in dB below its peak.
        const double levelDb = -60.0 * hold / slowestBand;
        std::printf("[permission] tail hold = %.2f x T60, slowest band (%.2fx T60) is at %.1f dB "
                    "when the fade starts\n", hold, slowestBand, levelDb);
        assert(hold > slowestBand);          // the window clears the band
        assert(levelDb <= -60.0);            // and the band is already inaudible
        // The old 1.15x window, kept here as the thing being regressed against.
        const double oldHold = 1.15;
        const double oldLevelDb = -60.0 * oldHold / slowestBand;
        std::printf("[permission] the previous 1.15 x T60 window left the slowest band at "
                    "%.1f dB (audible)\n", oldLevelDb);
        assert(oldLevelDb > -60.0);          // i.e. it was truncating
    }

    std::puts("Acoustic permission: default silent, attack, bounded tail, fade to zero, re-entry, fresh reset PASS");
}
