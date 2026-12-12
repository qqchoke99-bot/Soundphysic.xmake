// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Source-only; not run.
#include "spr/JavaSoundEventWire.hpp"
#include <limits>
using namespace sprbedrock::spr::java_snapshot;
int main() {
    SoundEvent e; e.kind = SoundEventKind::SourceUpdate; e.epoch = 1; e.tick = 2;
    e.sequence = 3; e.sourceToken = 4; e.x = 1; e.y = -2; e.z = 3;
    std::vector<std::uint8_t> frame;
    bool ok = encodeSoundEventFrame(e, frame) && frame.size() == 72 &&
        frame[3] == 68 && frame[4] == 'S' && frame[6] == 'S' && frame[15] == 2;
    const auto previous = frame;
    e.x = std::numeric_limits<double>::quiet_NaN();
    ok = ok && !encodeSoundEventFrame(e, frame) && frame == previous;
    e.x = 0; e.y = 0; e.z = 0; e.kind = SoundEventKind::SourceStop;
    ok = ok && encodeSoundEventFrame(e, frame);
    e.sourceToken = 0;
    ok = ok && !encodeSoundEventFrame(e, frame);
    return ok ? 0 : 1;
}
