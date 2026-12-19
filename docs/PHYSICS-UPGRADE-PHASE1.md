# Physics upgrade - Phase 1 (air absorption, room modes, diffuse reflection)

Status: **code complete, statically checked (`g++ -fsyntax-only`), not built, not
executed, not device-verified.** Written under the "no local builds/tests" rule;
the three new host tests exist but have not been run.

Phase 1 is the cheap-wins tier of the realism upgrade: three physically real
effects that were missing from the measured pipeline, each implemented where the
data already exists and each gated so the shipped baseline mix stays untouched
when RT Audio is off.

## 1. Air absorption on the direct path (ISO 9613-1)

**File:** `include/spr/AirAbsorption.hpp`, wired in
`src/audio/FmodSourceOcclusion.cpp` (RT Audio branch of `update()`).

Real air eats treble with distance: oxygen/nitrogen vibrational relaxation makes
a far-away voice dull, not just quiet. SPZR had no distance-dependent spectral
loss on the direct path at all.

* `isoAirAbsorptionDbPerMeter(f, T, RH, p)` implements ISO 9613-1:1993
  equations (3)-(5) (Sutherland-Bass relaxation model), verified against the
  standard's Table 1 to <1 %:

  | conditions | frequency | ISO Table 1 | this code |
  |---|---|---|---|
  | 20 C / 50 % RH | 1 kHz | 4.66 dB/km | 4.665 dB/km |
  | 20 C / 50 % RH | 8 kHz | 105.3 dB/km | 105.29 dB/km |
  | 20 C / 50 % RH | 10 kHz | 159 dB/km | 158.84 dB/km |
  | 10 C / 70 % RH | 1 kHz | 3.66 dB/km | 3.658 dB/km |

  Humidity enters as molar concentration `h = RH_percent * p_sat / p_a` (ISO
  clause 6.4). Temperature/RH are parameters, so biome weather can feed them
  later without touching this file.

* `airAbsorptionCutoff(distance)` converts the loss at a reference 8 kHz into
  the cutoff of a 2-pole lowpass that reproduces it
  (`fc = f_ref / (10^(L/10) - 1)^(1/4)`), returned in the
  FmodSourceOcclusion `cutoffNorm` units (x * 20000 Hz). Reference-air results:

  | distance | loss @ 8 kHz | rendered cutoff |
  |---|---|---|
  | 16 m | 1.69 dB | 9.6 kHz |
  | 48 m | 5.05 dB | 6.6 kHz |
  | 96 m | 10.1 dB | 4.6 kHz |
  | 512 m | (floored) | 1.0 kHz floor |

* Applied as `directCutoff = min(occlusionCutoff, airCutoff)` in the RT Audio
  branch only, and only while the existing **Occlusion Lowpass** toggle is on
  (it is the direct-path muffling family; a user who turned it off keeps a flat
  path). No new DSP instances, no new casts - the per-channel 2-pole filter
  already exists.

**Deliberately not changed:** the reverb tail. OpenAL's EAX
`AIR_ABSORPTION_GAINHF` is already pinned at 0.994, which through the EAX decay
limit is equivalent to -0.052 dB/m - i.e. ISO air absorption at ~5.5 kHz, over
the decay path. The artistic `sizeMetres / 190` HF term in
`RoomAcousticController` (material/size darkening) is intentionally left alone;
replacing it with pure ISO would *brighten* caverns and regress voicing that was
tuned by ear.

## 2. Room modes in small hard enclosures

**Files:** `include/spr/RoomModes.hpp`, published through
`FmodMasterEfxBridge::publishRoomShape(..., modeBoost)` ->
`OpenAlSoftEfx::applyReverbShape(..., modeBoost)` -> EAX `DECAY_LFRATIO`,
computed in `BedrockRuntime` from the directional measurement.

Sabine assumes a diffuse field; below the Schroeder frequency
(`f_s = 2000 * sqrt(T60 / V)`) a small hard room is modal instead: bass builds
up and rings longer than the broadband T60. A 3x3 stone room is the textbook
case, and the pipeline previously rendered it with flat LF decay ratios
(1.00-1.06), so only loudness differed between a stone box and a wool box.

* `computeModeBoost(size, absorption, enclosure, decay)` returns a 0..1
  strength as the **product** of the four physical preconditions (any missing
  precondition zeroes it): size (4 m full -> 14 m gone), hardness
  (absorption <= 0.10 full -> 0.34 gone), enclosure (0.45 -> 0.85), and an
  audible tail (decay 0.12 s -> 0.40 s). Halls, caverns, shelters, soft rooms
  and anechoic spaces are exactly 0.
* The bridge passes it to each reverb band's `DECAY_LFRATIO`, scaled from the
  loopback baseline `{1.00, 1.01, 1.04, 1.06}` toward mode targets
  `{1.15, 1.50, 1.75, 1.90}` (EFX caps the ratio at 2.0). Band 0 barely moves
  so the early cluster stays tight; the boost grows with band length where the
  tail's body lives.
* Gating: `roomFeatures.rtAudio` in `BedrockRuntime`. RT Audio off publishes
  `modeBoost = 0`, which lands exactly on the shipped LF ratios. The parameter
  defaults to 0 at every call site, so all existing tests and the Legacy path
  are byte-identical.

## 3. Diffuse reflection for rough materials

**File:** `include/spr/SppRoomMeasurement.hpp` (`detail::scatterReflection`).

The material table has carried a `diffuse` flag (gravel, grass, grass_block,
sand, soul sand/soil, snow, moss, wool, honey...) since the upstream port, but
nothing consumed it: every SPP bounce mirrored specularly regardless of wall.

* On each bounce, `world.acousticsAt(hit.block)` is consulted; diffuse
  materials blend the specular path 0.85 toward a **deterministic**
  cosine-weighted hemisphere sample around the normal (keyed by ray index +
  bounce, so repeated 500 ms probe runs do not shimmer). The blend keeps a
  positive normal component by construction.
* Physical effect: coherent early energy moves into the late field - exactly
  what a rough wall does. Stone/glass/wood (diffuse = false) keep the exact
  pre-feature specular path, so indoor stone-room measurements are unchanged.
* Cost: one material lookup per bounce (<= 64 x 3 = 192 per probe run at 2 Hz).

## Tests (written, NOT executed)

* `tests/air_absorption_test.cpp` - Table 1 values, monotonicity, degenerate
  inputs, cutoff mapping round-trip (the rendered filter's loss at 8 kHz must
  equal the ISO loss), distance ordering, range floors.
* `tests/room_modes_test.cpp` - strong boost for the textbook room, zero for
  each missing precondition, monotonic size response, fail-closed on NaN.
* `tests/spp_diffuse_scatter_test.cpp` - `scatterReflection` identity at
  amount 0, determinism, hemisphere constraint, key variation; end-to-end
  specular-vs-diffuse sealed box where late/port statistics must diverge while
  the measurement stays valid.

Registered in `tests/CMakeLists.txt`. All 27 affected translation units pass
`g++ -fsyntax-only` with the project's host flags (including the pre-existing
consumers of `applyReverbShape`/`publishRoomShape`, which compile unchanged
against the defaulted parameters).

## What Phase 1 does NOT claim

* No HRTF, no per-source reverb sends, no diffraction around corners - those
  are Phase 2/3 candidates and have their own cost/risk profile.
* Numbers above (Table 1 match, cutoff table) were computed with Python
  against the ISO standard during development; the C++ was verified by
  syntax check only, never executed.
* Realism claims remain engineering estimates until a device listening test
  exists: air absorption should read as "distant sounds are duller", modes as
  "small stone rooms sound boomy", scattering as "gravel rooms sound less
  glassy".
