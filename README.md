# Sound Physic Zero Remastered (SPZR)

SPZR is an Android audio-enhancement mod for Minecraft Bedrock. It adds more
space-aware ambience and moving-sound effects while keeping the game's normal
sound content and controls.

## Features

- **Reverb** — adds room ambience, with different character for enclosed spaces
  such as rooms, tunnels, and caves.
- **Echo** — adds distinct reflected echoes in suitable large environments,
  separate from the diffuse reverb.
- **Occlusion** — makes 3D sounds behind walls and obstacles quieter and more
  muffled. The **Sound Occlusion** and **Occlusion Lowpass** controls can be
  toggled separately.
- **Occlusion Volume** — an independent control for lowering the direct level of
  obstructed sounds; clear-path sounds are intended to remain unaffected.
- **Doppler Effect** — shifts the pitch of moving 3D sounds as they pass or move
  relative to the listener.
- **RT Audio (Beta)** — experimental reflected-audio behavior. Off by default;
  leave it off unless you specifically want to try the beta.

### HRTF warning

**HRTF is unfinished. Do not enable or use it; it can make the audio experience
worse. Keep HRTF disabled.**

## Compatibility and package choice

SPZR packages are for **Android arm64-v8a** and a compatible LeviLamina-based
launcher/runtime. Choose the package matching your Minecraft Bedrock version:

- **26.70 Experimental:** the replacement for the former 26.52 build target.
  Its Android build and device behavior have not yet been verified. It is
  gated by the investigated 26.70 RVA fingerprint (not a cryptographic check).
- **Newer Support:** the separate 26.60/26.62 edition
  (`SPZR-Newer-Support-0.2.0.0-mc26.60+.levipack`); retain it for 26.62.

Use only one SPZR edition at a time. Do not assume the 26.60+ label establishes
compatibility with 26.70; see `research/BEDROCK_26_70_RE.md`.

Install the matching `.levipack` using your compatible launcher, then enable or
disable SPZR features from its mod/feature menu. The main Reverb, Echo,
Occlusion, Occlusion Volume, and Doppler features are enabled by default;
RT Audio and HRTF are off by default.

## Project status

SPZR is under active development. Automated tests cover the audio and acoustic
features, but behavior can vary by game version, device, and multiplayer
conditions. In-game validation is still important; no claim is made that every
configuration or multiplayer scenario has been verified.

## Licensing

The project includes GPL-3.0-licensed material derived from Sound Physics
Remastered; the full project GPL text is in [`LICENSE`](LICENSE). Identified
SPZR-original files under `src/` carry `GPL-3.0-only AND MIT`, meaning **both
licenses apply together**, not as a choice. The scope and MIT terms are in
[`src/LICENSE`](src/LICENSE). Other derived and third-party components retain
their own licenses and notices; see [`assets/NOTICE`](assets/NOTICE),
[`assets/SPP-LICENSE.txt`](assets/SPP-LICENSE.txt), and the relevant vendor
license files.
