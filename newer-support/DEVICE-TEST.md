# What your 1.26.62 log proved, and what changed

## TL;DR

You were running **SPZR Newer Support 0.1.9.6**, which hooked the **wrong function**.
The hook was installed, the FMOD tap was attached, 79 `playSound` calls were counted —
and `gameUpdateFrames = 0`, so no acoustics ever ran. The fix is committed and built.

## The exact proof (from your log)

```text
ClientInstanceUpdate entry 0x78dd2dce58 (matched=0x78dd2dce58, variant=3, ... preindex-entry)
ClientInstanceGetLocalPlayer resolved at 0x78dd2ed6d0 (slot 31)
ClientInstanceGetRegion      resolved at 0x78dd2ed63c (slot 30)
BlockSolid thunk vtable slot=55 (0x1b8, decoded=true)
...
gameUpdateFrames = 0     (also 0 at unload, with playSoundCalls = 79)
```

Your `getLocalPlayer` address pins the load base:

```text
0x78dd2ed6d0 - 0x09b7f6d0 (real 1.26.62 getLocalPlayer) = 0x78d376e000
0x78dd2dce58 - 0x78d376e000                                = 0x09b6ee58
```

`0x09b6ee58` is the **dead non-virtual UI screen callback** my earlier 1.26.60 report
mis-identified as `ClientInstance::update`. It has no vtable slot and the frame loop never
calls it. That is why the tap worked (it hooks `libfmod.so`, which is fine) but nothing
else did.

## The frame-hook fix (0.1.9.8)

| | 0.1.9.6 (broken) | 0.1.9.8+ |
| --- | --- | --- |
| Hook target | `0x09b6ed98` / `0x09b6ee58` (dead UI callback) | **slot 24 (+0xC0)** of `_ZTV14ClientInstance` → `0x09b7b278` / `0x09b7b338` |
| ABI | `void *(void*, bool)` | `uint64_t(void*, u64, u64, u64, u64)` — forwards `(x0,x1,x2)`, returns untouched `x0` |
| Resolution | prologue pattern + anchor | pattern **+** 2-bool anchor **+** RTTI `_ZTS14ClientInstance → _ZTI → _ZTV+16` vtable, all three cross-checked |
| Chaining | 16 B stubs | 4/8/12/16/20 B stubs, including the case where the `str d8` opener was displaced |
| `libfmod.so` | `RTLD_NOLOAD` on the soname only | soname → full path (your `Minecraft_1.26.62.1/arm64/libfmod.so`) → in-memory ELF `DT_GNU_HASH`/`DT_HASH` |
| Logging | file only | **file + logcat** |

Both 1.26.60 and 1.26.62 were verified: the 72-byte head of slot 24 is byte-identical on
both, and every one of the six signature variants hits exactly once on each binary.

## Install this instead

`SPZR-Newer-Support-0_2_0_0-mc26_60.levipack` (or the `.zip`), from the CI artifacts.
Enable only that edition; do not enable the old `0.1.9.6` package at the same time.

## What the log should now say

```text
runtime library: path=/data/data/org.levimc.launcher/files/minecraft_libs/Minecraft_1.26.62.1/arm64/libminecraftpe.so version=1.26.62.1
ClientInstanceUpdate cross-verified: RTTI vtable slot 24 (+0xc0) == pattern target 0x... , existingStub=0B
ClientInstanceUpdate verified at RVA 0x9b7b338 (1.26.62 build, slot 24)
first game frame active: client=... vtable=...
```

`gameUpdateFrames` should climb past 0 within a second of the world loading.

If it does not, the log now names the reason instead of going quiet. In particular, if it
ever says:

```text
REFUSING to keep the hook: 0x... is RVA 0x9b6ee58, the dead non-virtual UI screen callback ...
```

then a stale 0.1.9.6 library is still installed and the package was not replaced.

## Logcat

Previously only the preloader logger reached logcat, so the entire state dump existed only
in `spzr-log.txt`. Every diagnostic line is now mirrored to logcat as well:

```bash
adb logcat -s "SPZR Newer Support"
```

The file is still written next to the mod (`spzr-log.txt`, previous run kept as
`spzr-log.prev.txt`), so either source works. Two other message fixes: the tap teardown
line no longer says `(no attempt recorded)` when the tap actually ran and was detached by
teardown, and a genuine "FMOD not mapped yet" retry records its own reason.

## 0.1.9.9: the three things reported after it started working

### 1. "Occlusion gets instant but reaching us it is not smooth and weird"

That was real, and it was in the mixer, not the raycast. `FmodSourceOcclusion` ramped
between two *unsmoothed* values over a single DSP block (~10.7 ms). The 20 Hz game-thread
publish feeds it a raycast that is binary per wall, so one door frame, slab, stair, or leaf
edge entering the sightline flips a traversal and the block ramps the whole step at once -
a click on every corner.

Now the targets themselves are slewed before the ramp:

| | 0.1.9.8 | 0.1.9.9 |
| --- | --- | --- |
| Blocked (`tau`) | one-block ramp | 75 ms close / 115 ms open |
| Lowpass shelf | one-block ramp | 95 ms |
| Clear line of sight | one-block ramp | 30 ms (`~95%` in 90 ms) |
| Teleport snap | 0.55 per block | 0.70 per block |

Measured worst block-to-block envelope step: **98.7% of the full swing before, 29.5% after**
(that comparison is now a regression test, `fmod_source_occlusion_test`).

### 2. "Reverb time is much less than the actual thing; change the ray from 20 to 24"

Two separate things, and the ray count was not the one that mattered.

**The rim ring is now 24 rays** (`kHorizonRays`, 15 deg spacing, matching the level wall
ring instead of being coarser than it). Measured effect on room acoustics: **none** - T60
moved by <= 0.02 s in every room, cave, canyon, tunnel and forest case tested. The rim ring
feeds enclosure *classification*, not decay, so this is a robustness/consistency change.

**The real cause of short reverb tails is elsewhere, and is not fixed yet.** Measured:

| space | measured T60 | Sabine for the same geometry |
| --- | --- | --- |
| 9x9x3 wooden hut | 0.35 s | 0.6-1.5 s |
| 15x15x5 wooden house | 0.63 s | 1.6-2.4 s |
| 21x21x7 wooden hall | 0.89 s | 1.4-3.4 s |
| 40x22x18 stone cavern | 11.2 s | 6-12 s |

Small rooms come out ~2-3x shorter than the room they represent, while big caverns are
already at or above it. The cause is the per-block **absorption** the probe derives from the
material table: `0.80 * exp(-1.90 * reflectivity)` makes wood (0.40) a 37%-absorptive
surface, so a wooden house is modelled as an anechoic chamber rather than as plasterboard.
Changing that constant changes every room in the game, so it was deliberately not bundled
into this fix.

> **Status: declined by the author (2026-11-19).** The current room lengths are considered
> acceptable, so this stays as-is. The numbers above are kept only so the analysis is not
> lost if it is ever revisited; do not re-raise it as a pending item.

### 3. "echo=false even with the toggle on, and sometimes echo=true but I hear nothing"

Both are real and both are visible in your log.

`echo=false` is *correct* most of the time: echo only authorises for large enclosed
caverns (>= 11 m lateral span, >= 52% ceiling), opposing sheer cliffs, wide galleries and
tall cliff faces. Houses, forests, villages, porches and open fields are strictly zero **by
design** - that rule is what stops every tree from echoing. In your log 39 of 416 room
reports had echo authorised, all of them in caverns and tunnels.

`echo=true` that you cannot hear is the bug, and 0.1.9.9 attacks two causes:

The authorised send was tiny - `echo(g=0.025..0.090)` with feedback `0.00..0.19`. That is
a discrete repeat more than 20 dB under a diffuse tail playing at full level in the same
space, so it is masked. The cavern trim that produced it (0.72 falling to 0.55 as T60 grew)
is now 0.95/0.80, i.e. the repeat is at the same perceptual level as the tail.

**What I could not fix by raising the level: masking.** OpenAL Soft's Echo effect caps its
tap at `AL_ECHO_MAX_DELAY = 0.207 s`. A cavern with a 0.7-1.6 s tail buries a 0.2 s repeat
no matter how loud it is, and no send gain or feedback value changes that. Making echo
audible in *long*-decay caves needs either a second echo tap fed from a delayed copy, or
gating echo to spaces whose tail is short enough for the tap to land outside it. I did the
second part (the trim now favours `T60 <= 0.6 s` spaces) and left the first for a decision,
because it is a structural change to the EFX graph rather than a tuning constant.

Echo remains strictly zero by design in houses, forests, villages, porches and open fields.
That rule is what stops every tree and every wall from echoing, and your log shows it
working: 39 of 416 room reports had echo authorised, all in caverns and tunnels.

## 0.1.9.9 follow-up: the long tunnel that was "wet but had no reverb"

Reported as: 1 wide, 2 high, very long tunnel — feels only wet, no reverb return.
That description was accurate, and it was two independent defects.

**1. Density was derived from the corridor's width, not its length.** Every tunnel had its
acoustic size forced to `minLateralSpan * 1.6` clamped to 2.5..18 m, so a 121-block bore was
rendered as a 2.5 m closet. That gives OpenAL modal density 0.001, and EAX reverb at density 0
packs all its echoes into one short cluster: you hear a diffuse wash with no discrete tail.
Measured density was **0.00** while `environmentWet` read 0.69 — which is exactly "wet but no
reverb return". Axial length now contributes (0.45 x length, capped) and density reaches 1.00.

**2. Sabine over a tube saturates, so a longer tunnel never rang longer.** The decay box was
capped at a 24 m stub, and widening that cap alone provably changes nothing: over a tube, volume
and surface area grow together and T60 converges to a constant. The physics it was missing is
the discrete train of axial returns arriving every round-trip length, decaying by perimeter
loss — which is what a corridor actually sounds like. Added as a log-growth term damped by
perimeter hardness.

Measured on a 1x2x121 bore:

| bore | before | after | density before -> after |
|---|---|---|---|
| stone | 0.13 s | **1.54 s** | 0.00 -> 1.00 |
| dirt | 0.09 s | **0.38 s** | 0.00 -> 1.00 |

Nothing outside tunnels moved: forest, rolling hills, village street, house interior, 1x1 dig
shaft, 3x3 strip mine, cavern reverb/echo budgets and sustained-cavern loudness are identical to
the previous build for build. Absorptive ground still gives a dead tunnel, which is correct —
a dirt tunnel should not ring like a mineshaft in stone.
