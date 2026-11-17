# SPRZ-EFX 0.1.8.6 cave-exit work

## Base and provenance

This worktree is based on the recovered 0.1.8.5 beta source archive downloaded from Google Drive, not the earlier 0.1.8.1 seed. The recovered archive is retained separately at `/home/user/google_drive/SPRZ-EFX-0.1.8.5-beta-source.zip`; SHA-256: `9b510a0e44b32aab9b541b5e23857d48b206c5b0e6671d3c2dde6c51f7d4a297`.

## Change intent

- Measure upward sky visibility separately from overall ray hits. Classify open terrain only when open sky is at least 0.75 and enclosure is below 0.60.
- In open terrain, set new reverb/echo send targets to zero. The audio worker smooths sends down (350 ms fall, 80 ms rise) through per-send low-pass filters.
- Do not zero EAX reverb effect gain, decay, or echo feedback as part of the reverb gate. Reverb output remains blended at the last enclosed-space wet level so the accumulated tail can be rendered and decay naturally.
- Preserve the last reverb room shape on an open-terrain measurement rather than replacing it with a short outdoor decay.
- Run periodic acoustic evaluation on the game update cadence even if the optional FMOD source-tap hook is not installed.

## Verification performed

- Verified the recovered 0.1.8.5 ZIP integrity with `unzip -t`; SHA-256 above.
- Direct host test builds and runs passed for `environment_probe_test`, `environment_raycast_test`, and the new `send_smoothing_test`.
- Host syntax compilation passed for `BedrockRuntime.cpp` (using a temporary logger shim), `FmodMasterEfxBridge.cpp`, and `OpenAlSoftEfx.cpp`.
- Full CMake configure/build was not possible in this workspace: `cmake` is not installed.
- No Android build or device run has been performed. In particular, the device-reported `gameUpdateFrames=0` / `acousticUpdates=0` condition remains unverified; the frame-hook resolver may still prevent the game-thread update function from running. Do not treat the cave-exit behavior or live acoustic update path as device-confirmed until the log shows increasing game-thread frame and acoustic-update counters and a cave-to-open transition is heard.
