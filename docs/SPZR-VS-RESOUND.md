# SPZR vs Resound: what transfers, and what cannot

Both mods put a live reverb on Bedrock 1.26.52 audio. They reach the mixer from
opposite sides, and almost every mistake in the SPZR beta so far came from moving a
fact across that boundary without re-checking it.

    SPZR     : OpenAL Soft EFX      (our own ALC loopback render, our own graph)
    Resound  : FMOD                 (the game's own mixer, its dsp graph)

Anything below the boundary is shared and can be borrowed directly. Anything above
it has to be re-derived for OpenAL or it is a guess wearing another mod's clothes.

## Shared below the boundary (borrowed, verified, keep using)

These are facts about the *game*, not about the audio engine, so they transfer as-is
and are already in SPZR:

| Fact | Value | Where SPZR uses it |
| --- | --- | --- |
| `ClientInstance::getRegion` vtable slot | 31 | `BedrockRuntime` region read |
| `Actor` state-vector component offset | 0x208 | listener position |
| Target build | 1.26.52, arm64-v8a | everywhere |
| Game-thread pump cadence | every frame, probes throttled | `onClientUpdate` |
| Listener goes through FMOD, not the player actor | path tracing must share the listener's scale | `publishAcoustics` input |

Also shared, and learned the hard way on Resound's side first:

* **A verification gate that fails closed becomes the outage.** Resound's 12-field
  exact-match check on `FMOD_REVERB_PROPERTIES` refused to write anything when a
  build reported one field normalised by ten, and the mod was silent for two
  releases with every other stage healthy. SPZR had the same shape: a log-format bug
  hid the FMOD tap failure, then a missing aux send made the graph silent while the
  bridge reported a million healthy blocks.
* **Log the decision, not the intention.** Every stage that can silently do nothing
  needs a line that says what it actually did: `reverbSendWired`, `lastReverbSend`,
  `wiredSends`, `attachedSources`, `processedBlocks`.
* **One warning per cause.** Both projects shipped builds that wrote hundreds of
  identical lines per second and buried the one line that mattered.

## NOT transferable (this is where SPZR went wrong)

| Resound fact | Why it does not hold for OpenAL Soft |
| --- | --- |
| Echo is audible, reverb is not | Resound's echo is an `FMOD_DSP_TYPE_ECHO` in a group; SPZR's is `AL_EFFECT_ECHO` on an aux slot. "Echo works" in one says nothing about the other. In SPZR the audible echo was the loopback render's own one-block history, because no aux send was connected at all. |
| "Rides the echo route because every device confirms it" | That workaround exists because FMOD's reverb instance can bind zero parameters and sit silent. OpenAL has no such concept: a slot either has a connected send or it does not, and `alc/alu.cpp` skips the wet path entirely when it does not. The fix is wiring, not substitution. |
| `FMOD_REVERB_PROPERTIES` (12 floats, field order, per-build scaling) | OpenAL Soft takes `AL_EAXREVERB_*` properties by name on an `AL_EFFECT_EAXREVERB`; there is no struct to lay out and no scaling to discover. |
| `System::setReverbProperties` / `ChannelControl::setReverbProperties` / reverb instance 0 ownership | FMOD API surface. Nothing equivalent exists in OpenAL; the analogue is `alSource3i(AL_AUXILIARY_SEND_FILTER)` plus an effect slot. |
| `FMOD_DSP_TYPE_SFX_REVERB`, `DSP::getParameterInfo` parameter discovery | FMOD DSP parameters. OpenAL parameters are fixed enum properties read back with `alGetEffectf`. |
| Channel-group walks, `lockDSP`/`unlockDSP` around graph edits | FMOD graph rules. SPZR's graph is private to its worker thread and has no concurrent editor. |
| 32-channel cap, `initFlags` (`FMOD_INIT_DISABLE_REVERB`) | FMOD init. SPZR's loopback device is ours; its send count is `ALC_MAX_AUXILIARY_SENDS` (2 on the test device). |

## The one thing Resound structurally cannot lend

SPZR hears the game's audio only as a **master bus copy**: one DSP on the master
channel group, mixed into a stereo block, rendered through our own EFX context, and
returned one block later. Every source arrives at the reverb already summed.

That has three consequences Resound does not have to deal with:

1. **Per-source sends are not possible on the real mix.** OpenAL ties a send to a
   source, and the game's sources belong to FMOD. Spatial reverb has to come from
   the mix itself (the loopback sums to stereo) or from per-source work done inside
   FMOD, which SPZR deliberately does not do.
2. **The direct filter and the send are on the same loopback source.** Any change to
   `AL_DIRECT_FILTER` affects the whole world mix at once; there is no per-sound
   occlusion through this path (that is why a second, per-channel FMOD DSP exists for
   occlusion volume).
3. **Latency is one block and cannot be less.** FMOD can only return audio it has
   already produced; the worker renders the previous block. Resound, editing the
   game's own graph, has zero added latency.

## Where a problem should be looked for

| Symptom | Look here | Not here |
| --- | --- | --- |
| No reverb, echo audible | is the send connected (`reverbSendWired`) and is `lastReverbSend` above zero | FMOD struct layout, reverb instance ownership |
| No reverb and no echo | master DSP attached, blocks processed, `acousticUpdates` climbing | effect parameters |
| Reverb always the same room | `lastReverbSend` climbing with the probe, per-band `sendGain` | decay time, band tuning |
| Sounds unoccluded | `attachedSources` (nothing attaches a DSP by itself) | direct filter on the loopback |
| Everything silent | `dryOnlyBlocks` vs `processedBlocks` | wiring |

## Sources consulted

* Resound fork in this workspace: `docs/DESIGN.md` (reverb instance rationale,
  first device log, the verification-gate outage), `src/acoustics/PropagationModel.hpp`
  (the "ride the echo route" workaround and why it exists).
* Vendored OpenAL Soft in this workspace: `alc/alu.cpp` (`sendslots[i]` gate and the
  send-gain computation), `core/voice.cpp` (wet params per send), `al/source.cpp`
  (`AL_AUXILIARY_SEND_FILTER`).

## Related

A second comparison, against the FMOD-based `libSoundPhysicz.so`, is in
[`SPZR-VS-SOUNDPHYSICZ.md`](SPZR-VS-SOUNDPHYSICZ.md). It is the same conclusion reached
from a different direction: an FMOD mod can act per channel, and SPZR cannot.
