# RT Audio (Beta) ray-trace simulation

Reproducible figure showing what the `RT Audio (Beta)` toggle actually does to the
measured reflection pattern in a 5x5x5 stone room.

The picture is drawn from a **real** run of the shipped measurement code
(`spr::measureSppRoom`, `include/spr/SppRoomMeasurement.hpp`), not from an artist's
impression. `main.cpp` builds a voxel room, runs the environment probe and then the SPP
room measurement, re-traces the identical 24-ray x 3-bounce set so the paths can be
drawn, and writes every number and every segment to a data file. `render.py` draws the
figure from that file only.

## Build and run

```sh
g++ -std=c++20 -O2 -Iinclude -Isrc -Ivendor/openal-soft-full/include \
    -o /tmp/rt_sim tools/rt_audio_sim/main.cpp src/spr/AcousticEvaluator.cpp

/tmp/rt_sim assets/rt-audio-sim-data.txt
python3 tools/rt_audio_sim/render.py assets/rt-audio-sim-data.txt assets/rt-audio-sim.png
```

`render.py` needs Pillow (`pip install pillow`).

## Measured result (sealed 5x5x5 room, listener inside it)

| quantity | value |
|---|---|
| rays cast | 72 |
| visible returns | 65 |
| early visibility | 1.000 |
| mean visible distance | 5.90 m |
| `REFLECTIONS_DELAY` (on) | 17.2 ms |
| `REFLECTIONS_DELAY` (off) | 1.0 ms |
| `REFLECTIONS_GAIN` (on) | 0.550 |
| `REFLECTIONS_GAIN` (off) | 1.180 |
| port chamber | OFF |

17.2 ms is the measured mean path length divided by the speed of sound (5.90 / 343).
The off-state values are the loopback voicing constants that the toggle restores
exactly, which is why off is bit-identical to the pre-feature build.

## What the figure does not claim

- It is not one discrete tap per wall. `REFLECTIONS_DELAY` shifts OpenAL Soft's four
  fixed early taps; the audible change is *when* the early cluster arrives.
- The rays fire from the listener, so a source and listener in the same room share one
  cluster. That is the known limitation of the current design, visible in the data.
- The port chamber (returns from a connected space) correctly reports OFF here: nothing
  in a 5 m room travels the >= 17 m required to qualify, doorway or not.
