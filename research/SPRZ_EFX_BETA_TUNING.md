# SPRZ EFX beta tuning from device test

User's device report for 0.1.3-beta:
- Master FMOD DSP attaches at 24 kHz.
- Echo is audible but too aggressive/loud and seems location-dependent/odd.
- Reverb is not perceptible.
- Preserve the supplied waveform icon in the package.

For the next EFX update:
1. Keep OpenAL auxiliary send order explicit: Reverb on send/slot 0, Echo on send/slot 1. The FMOD side is a single master bridge DSP; do not describe these as separate FMOD graph nodes.
2. Make Echo substantially quieter by reducing its auxiliary-slot gain and feedback; keep its enable toggle working independently.
3. Raise Reverb's minimum send/gain so a room tail is audible, while retaining environment-based variation. Avoid coupling its audible presence to a near-zero ray-send value.
4. Add a later live processed-block status sample; the existing `processed=0` log is emitted immediately at attach and is only a startup snapshot.
5. The user explicitly rejected Occlusion Volume as a slider/config setting. Remove it from the Occlusion settings page and register it as its own top-level `Occlusion Volume` EFX module/toggle, like Reverb and Echo. When enabled, use a fixed preset of 35% direct loudness at full obstruction; clear-path sounds remain unchanged. When disabled, restore normal unattenuated direct level. This remains separate from the Occlusion Lowpass muffling toggle.
6. Package `assets/icon.png` (the user's waveform icon; SHA-256 `6564567704a955618aaf4874c011f85d9a12ed5a4580ca76cb0de29e50ea5f0e`).
