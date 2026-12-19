# RT Audio video-parity features (unbuilt, unexecuted)

Three features added after reviewing the ray-traced audio reference video
(Vercidium, "A First Look At Raytraced Audio") against the measured ray-trace
figure in `assets/rt-audio-sim.png`. Everything here was syntax-checked only
(`g++ -fsyntax-only`); nothing was built, executed, or device-verified.

## What already matched the video

| Video concept | Where it lives |
|---|---|
| Reverse raytracing from the player | `spr::measureSppRoom` — the exact rays in `assets/rt-audio-sim.png`, run by Modern Reverb |
| Echo timing from ray length | mean visible path → `REFLECTIONS_DELAY` / EAX late delay |
| Echo volume from returning rays | visibility → `sppGainMod` on 4-band sends and base energy |
| Clarity/muffling toward sources | SPR occlusion + RT Audio per-source reflection tracing |
| Indoor/outdoor from escaped rays | `openSky`, aperture escape loss, outdoor-echo classification |
| CPU + voxel tracing | all measurement runs on CPU against the block-voxel world |

## 1. Permeation exposed under Modern Reverb (the orange rays)

* Gate: `BedrockRuntime` sets `config.experimentalPermeation =
  rtAudioEnabled && reverbType == Modern` on the **per-source** evaluation only
  (the room measurement never gets the flag).
* Effect: `AcousticEvaluator` runs `measureVoxelPermeation` (≤ 8 extra casts,
  counted inside the existing source-ray budget) on already-blocked centerlines
  and may only **increase** obstruction. Incomplete probes leave occlusion
  unchanged; no wet path is ever opened. Legacy / RT Audio off keep the flag
  false, so the shipped mix is untouched.
* The probe itself is unchanged: `include/spr/PermeationProbe.hpp`, SPZR
  material coefficients (not Java explosion resistance), full-voxel
  approximation. See `docs/SPP-EXPERIMENT-PROGRESS.md`.

## 2. Denser Modern Reverb tracing

* `measureSppRoom` primary-ray ceiling raised 32 → **64** Fibonacci-sphere
  paths (3 bounces each; first leg 96 m, later legs 48 m). Inputs ≤ 32 behave
  exactly as before, so existing callers and tests are unaffected.
* The controller passes **double the stage primary** to the Modern probe,
  clamped by what is left of the 400-cast room budget after this stage
  (`budget.remaining() - primary`), with the old value as a floor. The room
  ceiling, the 50-ray chord-walk reserve, and the evaluator's own primary are
  all preserved; Legacy still casts nothing extra.

## 3. Sound visualization (accessibility)

* Engine: `include/spr/SoundVisualization.hpp` — pure, allocation-free.
  `computeSoundVizDots` fires a Fibonacci sphere of rays (default 12) outward
  from each audible source and records first surface hits as dots; radius =
  `0.12 + 0.55 × loudness`; class from `classifySoundName` (mob / block /
  ambient / music / generic prefix heuristic — cosmetic only).
* Budget: its own `VizRayBudget` (default **96 casts per tick**, fail-closed
  like `RoomRayBudget`). It never touches the room's 400-cast ceiling or the
  448 source budget.
* Wiring: `BedrockRuntime` gathers up to 8 positioned channels (nearest 6
  win the dot budget) at ~5 Hz when the toggle is on, sorts nearest-first,
  and writes one compact line per tick to the teed diagnostic log
  (`sound viz: N dots ...`).
* Toggle: RT Audio (Beta) card → **Sound visualization** (V2 dropdown +
  legacy `0/1` slider), `FeatureState::soundVisualization`, default **off**,
  persisted in `rt-audio.settings` as version 2
  (`SPZR_RT_AUDIO 2 <reverbType> <soundViz>`; version-1 files still load).
* Sound names come from a new lock-free seqlock ring in `FmodSourceTap`
  (`findChannelSoundName`), written once per explicit 3D channel in the
  playSound detour.

### Known limits (deliberate)

* **No on-screen drawing yet.** Dots exist as data + log lines; rendering
  them in-game needs a verified Bedrock render/debug-hook ABI, which the
  project rules forbid guessing. A future overlay reads the same dots.
* Loudness = latest occlusion gain × distance factor; it is a visibility
  aid, not a calibrated SPL.
* Name classification is a prefix heuristic; wrong classes are harmless
  (visual only).

## Tests (written, not executed)

* `tests/sound_visualization_test.cpp` — classification, dot production in a
  sealed room, loudness→radius ordering, inaudible/out-of-range rejection,
  dot cap, cast-ceiling fail-closed behavior, offline world.
* `tests/feature_state_test.cpp` — toggle defaults, switching, isolation.
* Registered in `tests/CMakeLists.txt` (with `BedrockBlockWorld.cpp`).
