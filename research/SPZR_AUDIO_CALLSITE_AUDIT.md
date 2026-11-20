# SPZR Bedrock/FMOD call-site audit — Minecraft 1.26.52.03

## Input artifact

Fetched from the user's MediaFire URL for static analysis only; not redistributed.

- `libminecraftpe.so`: ELF64 AArch64 Android shared object, 328,419,680 bytes.
- SHA-256: `53c4a86a8f3dbd7f0d48e440f8607d63c55100aeb364c80d19afefa8097e233a`.
- Embedded game version: `1.26.52.03`.
- Matched the workspace's prior signature report and `VALIDATION.md` exactly.
- Related `libfmod.so` is present at `binaries/1.26.52/libfmod.so`; Build ID `4b8a6d0f35523701689a1db408d649a9`.

## Native FMOD calls found

The game binary has direct undefined imports for FMOD C++ methods. This is useful because a hook on the exported FMOD wrapper can observe calls without guessing private game object offsets.

| FMOD method | AArch64 PLT in libminecraftpe | Observed call sites |
|---|---:|---|
| `FMOD::System::createSound` | `0x1298f8e0` | `0x110b7b98` |
| `FMOD::System::playSound` | `0x1298f900` | `0x110b8040`, `0x110bfddc`, `0x110c7840`, `0x110c81cc`, `0x110cb7d0` |
| `FMOD::ChannelControl::set3DAttributes` | `0x1298fa80` | `0x110bccc8`, `0x110c7570`, `0x110c76ac`, `0x110c7c34`, `0x110cb810` |
| `FMOD::System::set3DListenerAttributes` | `0x1298fba0` | `0x110c0714`, `0x110c077c` |
| `FMOD::ChannelControl::setVolume` | `0x1298f910` | several sites after `playSound` |
| `FMOD::ChannelControl::setPitch` | `0x1298f920` | several sites after `playSound` |
| `FMOD::System::createStream` | `0x1298fb00` | multiple sites |

Disassembly around `0x110b8040` confirms the AArch64 C++ ABI for `playSound`: `x0=System*`, `x1=Sound*`, `x2=ChannelGroup*`, `w3=paused`, `x4=Channel**`; the caller then applies 3-D attributes, volume, pitch, and unpauses. Other sites show the same output-channel contract. This establishes a viable source-creation interception point.

The game imports `getSoftwareFormat`, `set3DSettings`, `set3DNumListeners`, `getMasterChannelGroup`, `ChannelControl::set3DAttributes`, volume/pitch/pause methods, and `System::update`. It does **not** import custom-DSP creation; a port must resolve and validate that API from the matching FMOD library itself.

## Consequences for implementation

1. A global hook on the exported `FMOD::System::playSound` can obtain the newly created `FMOD::Channel*` after the original call. This is the cleanest source lifecycle point; many callers initially create paused channels, allowing a DSP to be attached before unpause.
2. `ChannelControl::set3DAttributes` supplies source position/velocity; `System::set3DListenerAttributes` supplies listener position/orientation. These can feed the SPR evaluator on a safe game-thread path.
3. `Sound` creation and stream variants both occur. A source bridge must account for streams, not assume all source PCM is resident or lockable.
4. No OpenAL wet route is inferred from imports alone. The DSP description layout/callback ABI and callback-to-worker buffering still require exact-version validation before audible processing is enabled. Any failed/unknown bridge path must preserve original FMOD audio.
