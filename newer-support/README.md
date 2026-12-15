# SPZR Newer Support (`0.2.0.0-mc26.60+`)

**SPZR Newer Support** is a separate, standalone edition of **Sound Physic Zero Remastered** built specifically for **Minecraft Bedrock `1.26.60+` (`26.60+`)** on Android `arm64-v8a` (LeviLauncher / PreLoader).

It does **not** replace or modify the original **OG 1.26.52** package (`Sound Physic Zero Remastered` / `SPZR-EFX-0_1_9_8.levipack` / `libSPZR.so`).

> The Android workflows now build a separate **26.70 Experimental** package
> instead of the former 26.52 package; the 26.60/26.62 Newer Support package is
> retained. 26.70 has static ABI findings but no completed Android build or
> device validation yet. See `research/BEDROCK_26_70_RE.md`. The older table
> below describes the historical 26.52 edition for reference.

## Historical Side-by-Side Edition Comparison

| Property | OG Edition (1.26.52) | Newer Support Edition (1.26.60+) |
| --- | --- | --- |
| Manifest Name | `Sound Physic Zero Remastered` | `SPZR Newer Support` |
| Version | `0.2.0.0` | `0.2.0.0-mc26.60+` |
| Target Minecraft | `1.26.52` | `1.26.60+` (`26.60+`) |
| Entry Library | `libSPZR.so` | `libSPZR_NewerSupport.so` |
| LeviPack File | `SPZR-EFX-0_2_0_0.levipack` | `release/newer-support/SPZR-Newer-Support-0_2_0_0-mc26_60.levipack` |
| ModMenu Module IDs | `spzr.*` | `spzr_ns.*` |
| CMake Flag | `-DSPZR_NEWER_SUPPORT=OFF` (default) | `-DSPZR_NEWER_SUPPORT=ON` |

> **Important:** Enable only the edition matching your Minecraft version on a given profile (`Sound Physic Zero Remastered` on `1.26.52`, or `SPZR Newer Support` on `1.26.60+`). Do not enable both simultaneously in the same game launch.

## What Changed for Bedrock 1.26.60+

Static AArch64 reverse-engineering of Minecraft Bedrock `1.26.60` (`libminecraftpe.so` + `libfmod.so`, see `research/BEDROCK_26_60_RE.md`) identified three breaking ABI changes relative to `1.26.52`:

1. **`ClientInstance::update(bool)` (`0x09b6ed98`)** — NDK Clang 19.0.1 lowered the callee-saved prologue from 6 store pairs to 5 and moved the `TPIDR_EL0` stack-canary register from `X25` (`59 D0 3B D5`) to `X23` (`57 D0 3B D5`). Newer Support matches 8..4 store pairs with any `X16..X31` canary register plus a register-generalized anchor fallback (unique `hits == 1`, inline-hook-chain safe).
2. **`ClientInstance` primary vtable (`0x1388fe70`) `-1` slot shift** — `getRegion()` moved from slot `31` to slot `30` (`+0xF0`, `0x09b7f57c`), `getLocalPlayer()` moved from slot `32` to slot `31` (`+0xF8`, `0x09b7f610`), and slot `32` (`0x09b7f680`) became a bare `RET` stub. Newer Support resolves both methods directly by unique signature and cross-checks their adjacent `[slot - 1, slot]` vtable pair at runtime while validating every returned `BlockSource*` vtable before binding.
3. **`Actor::mStateVectorComponent` `+0x20` layout shift (`+0x208` -> `+0x228`)** — Verified across `Actor`, `Player`, and `LocalPlayer` vtables via `getPosition()` (slot `13`, `0x0fd8e62c`) and `setPosDelta()` (slot `23`, `0x0fd9b858`), with `mPos = +0x00`, `mPosPrev = +0x0C`, `mPosDelta = +0x18` unchanged. Newer Support defaults to `+0x228` and automatically cross-checks/decodes `Actor::mStateVectorComponent` read-only from the live `LocalPlayer` vtable to survive future `26.70+` shifts without speculative calls.

Both editions share the audio, DSP, and safety implementation, including extended 30 s OpenAL Soft EFX reverb, long-tunnel/canyon echo, all 4 Occlusion toggle combinations, streaming music-disc repeated occlusion-toggle support, physical 3D Doppler, 16 KiB ELF page alignment, and strict zero EFX in menus/loading/pause/UI (with natural smooth pre-menu tail decay). The 0.2.0.0 acoustic-profile work is in progress. The raycast adapter maps resolved block identifiers through the BAR table. Newer Support has an experimental identifier reader gated to the exact 1.26.62 update and `BlockSource::getBlock` RVAs; its `BlockType` name-string layout is still inferred, not binary-verified. Other builds and any failed identifier reads report `unknown` and use the conservative fallback. Confirm the device log shows a BAR profile match before treating live per-block application as validated.

## Building Newer Support

```bash
cmake -S . -B build-android-ns -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-28 \
  -DANDROID_STL=c++_static \
  -DCMAKE_BUILD_TYPE=Release \
  -DSPZR_BUILD_ANDROID_MOD=ON \
  -DSPZR_NEWER_SUPPORT=ON

cmake --build build-android-ns --target SPZR --parallel

python3 scripts/package_levipack.py \
  --library build-android-ns/libSPZR_NewerSupport.so \
  --entry-name libSPZR_NewerSupport.so \
  --icon assets/icon.png \
  --version-header newer-support/VersionNewerSupport.hpp \
  --license assets/LICENSE \
  --notice assets/NOTICE \
  --output release/newer-support/SPZR-Newer-Support-0_2_0_0-mc26_60.levipack
```
