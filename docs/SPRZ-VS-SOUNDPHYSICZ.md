# SoundPhysicz vs SPRZ EFX

Comparing the mod you uploaded (`libSoundPhysicz.so`, 116,760 B) against SPRZ EFX
0.1.4.9-beta. Everything below is read off the shipped binary, not from a description:
`readelf` for imports and linkage, `strings` for the resolved symbol names, schema keys
and log format strings it carries.

## What the binary actually is

| | libSoundPhysicz.so | SPRZ EFX 0.1.4.9-beta |
|---|---|---|
| Size | 116,760 B, stripped | 2,917,056 B `libSPRZ.so` |
| Built with | NDK r29 | NDK r28c |
| Exports | `PLGetModRegistration` only | `PLGetModRegistration` |
| Links against | `libandroid`, `liblog`, `libpreloader`, `libc++_shared`, `libdl`, `libm`, `libc` | same set plus a statically linked OpenAL Soft |
| Audio engine imported | **none** | OpenAL Soft (compiled in) |
| Audio engine used at run time | FMOD, via `dlopen`/`dlsym` | FMOD only as a signal tap; effects run in OpenAL Soft |
| Own DSP graph | yes, one `createDSPByType` per session | yes, a master-bus DSP feeding a loopback render thread |

The decisive difference is in that table's last three rows. SoundPhysicz **is an FMOD
mod**. It imports no OpenAL symbol at all. It resolves FMOD through `dlsym` and hooks
the game's own mixer:

```
FMOD::System::playSound
FMOD::ChannelControl::set3DAttributes      (spatial placement)
FMOD::ChannelControl::setVolume            (occlusion volume)
FMOD::ChannelControl::setPitch
FMOD::ChannelControl::set3DOcclusion
FMOD::ChannelControl::setReverbProperties  (per-channel send level)
FMOD::ChannelControl::addDSP
FMOD::ChannelControl::getMode / isPlaying / get3DMinMaxDistance
FMOD::System::setReverbProperties          (the room: FMOD_REVERB_PROPERTIES)
FMOD::System::createDSPByType / DSP::setParameterFloat / DSP::release
FMOD::System::set3DSettings
FMOD::System::get3DListenerAttributes
FMOD::Sound::set3DMinMaxDistance
```

That is a channel-strip design. Every sound is grabbed as it starts, and its volume,
pitch, occlusion, lowpass and reverb send are set **on the channel that is mixing it**.
Nothing is copied, nothing is delayed, and the send goes into FMOD's own aux bus.

## Its settings surface

Read from the schema strings it registers with the mod menu:

- Reverb — "Reverb that follows the size and enclosure of the space"
- Reverb Level — "Overall loudness of the room reverb"
- Reverb Send Strength — "How much of each sound feeds the reverb"
- Decay Length Scale
- Max Echo Delay — "Longest early echo in caves and tunnels"
- Occlusion, Occlusion Volume — "Volume drop part of occlusion"
- Occlusion Lowpass / Muffle Cutoff — "Muffle filter part of occlusion"
- Wading Reverb Boost (dB) — "Extra reverb when standing or walking in water"
- Low-Speed Strength
- Per-Sound Send

It stores that in
`/sdcard/Android/media/org.levimc.launcher/SoundPhysicz/SoundPhysicz.json`.

Two things are worth taking from this list. First, **Per-Sound Send** is the concept
SPRZ structurally cannot express (see below). Second, the surface is small and every
knob is a single scalar applied to an FMOD call — the whole mod is 116 KB because it
delegates all actual audio work to the engine that is already mixing.

## How it decides the room

It hooks `ClientInstance`'s vtable (`pl::memory::resolveVtableFunction`, the same
launcher primitive SPRZ uses) and the client update tick, and it keeps its own player
state (`getPlayerState`). So it has the player position and world access on the game
thread, exactly like SPRZ. From there it derives an enclosure estimate and pushes it
out as `System::setReverbProperties` plus a per-channel send.

I can't tell you from the binary alone how many rays that enclosure estimate uses or
whether it measures per band. SPRZ definitely does more measurement: 32 environment
rays with 4 bounces by default, band-by-band send gains and cutoffs, plus per-source
occlusion raycasts against the block world. SoundPhysicz's strings suggest a simpler
enclosure-plus-decay model ("Reverb that follows the size and enclosure of the space",
"Decay Length Scale"). **Its reverb is coarse and immediate; SPRZ's is measured and
late.** That is the honest trade.

## Why SPRZ cannot simply copy it

Your standing rule was right and this binary is the proof of it: the mechanism that
makes SoundPhysicz work — `System::setReverbProperties` with `FMOD_REVERB_PROPERTIES`,
and `ChannelControl::setReverbProperties(i, wet)` per channel — exists only because
FMOD *is* the mixer in that build. SPRZ does not get to touch the mixer. OpenAL Soft
only ever receives a copy of the master bus, after FMOD has already summed everything.
That gives SPRZ three hard limits:

1. **No per-source sends.** One loopback source, one set of effect slots. Per-Sound
   Send is not expressible; the whole mix gets the same room.
2. **The direct filter is global.** Occlusion Lowpass in SoundPhysicz is per channel;
   in SPRZ a direct-path filter on the loopback affects everything at once.
3. **At least one block of latency, and no spatialisation.** The wet tail is a
   stereo render of a stereo copy. FMOD's per-channel 3D attributes cannot be
   reconstructed from it.

None of that is fixable by writing better code; it is what the two engines are. What
SPRZ gets in exchange is acoustics derived from actually raycasting the world rather
than from a heuristic enclosure number, and an echo that is a real `AL_EFFECT_ECHO`
rather than the one-block render history that was masquerading as one until 0.1.4.9.

## Stability, straight answer

**SoundPhysicz is the more stable of the two, and structurally so.** It is a small
mod that calls the game's own audio engine. Failure modes are "a hook misses and one
sound is not affected".

SPRZ embeds a full OpenAL Soft build, opens a second audio device, runs a render
thread, and mixes its output back into FMOD's master bus. Every bug in the 0.1.4.x
line came from that boundary: the soname/link failure in 0.1.4.2, the Mod Menu ABI
crash in 0.1.4.3, the signature range miss in 0.1.4.4, the PC-relative prologue
refusals in 0.1.4.7/8, and now in 0.1.4.9 two independent defects — a loopback source
with no auxiliary send (so OpenAL computed no wet path) and an EFX context that was
not current when the bands were configured (so every band write failed silently).
Both are fixed and both now have a test and a log line. But the honest summary is:
**SPRZ has more surface area, therefore more ways to break, and it took four
releases to get the reverb to make a sound.**

## What I'd take from it without importing FMOD

- **Adopt channels as they appear**, not on a polling tick. Its `playSound` hook works
  per sound because it acts the instant the sound starts. SPRZ now does the same thing
  within its own model (`FmodSourceTap::latestChannel` → `adoptChannel` every frame,
  added in 0.1.4.9). This is the fix for `attachedSources=0`.
- **Keep the settings surface small and named after what the player hears.** Its schema
  reads like a listening test ("Overall loudness of the room reverb"). SPRZ's config
  vocabulary is inherited from upstream SPR and some of it is not meaningful in this
  architecture — `reverbDistance`, for instance, has no per-source meaning here.
- **Fail visibly.** Its `dlsym failed: %s` and `set3DAttributes hook FAILED` strings
  are the right instinct; SPRZ's 0.1.4.9 equivalent is the `EFX send wiring:` line and
  the refusal to run a dry render silently.
- **Consider a wading/submerged boost.** It has one and it is cheap to add on the
  loopback: a proximity test against water blocks beside the listener, folded into the
  wet scalar. This is the one feature of its list SPRZ could adopt without lying about
  what its engine can do.

## Side by side

| | SoundPhysicz | SPRZ EFX 0.1.4.9 |
|---|---|---|
| Reverb engine | FMOD system reverb | OpenAL Soft EAX Reverb, 4 bands |
| Reverb send | per channel, real | one master copy, all-or-nothing |
| Room source | enclosure estimate from world | raycast measurement, per band |
| Raycasting | yes, scope unverified | 32 rays × 4 bounces (configurable) |
| Occlusion | per channel, volume + lowpass | per source DSP slot, volume + lowpass |
| Echo | early-reflection delay | `AL_EFFECT_ECHO` on its own slot |
| Underwater / wading | yes | no |
| Latency added | none | ≥ 1 block (~11 ms at 24000 Hz) |
| Binary size | 117 KB | 2.9 MB |
| Ways to fail | few | many, all at the engine boundary |
| Current state | stable | reverb wired and tested, awaiting one device confirmation |
