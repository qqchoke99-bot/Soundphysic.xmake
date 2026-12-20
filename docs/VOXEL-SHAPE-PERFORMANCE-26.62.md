# Voxels Shape performance patch — Minecraft Bedrock 1.26.62

This source package's directory/version label says `26.70-experimental`, but
this patch is intended for the user's **Minecraft Bedrock 1.26.62.1** runtime.
Build the **Newer Support 1.26.60+** edition, not the separate 26.70 target.

## What caused the frame-time pressure

With `Voxel Shapes` enabled, each Bedrock DDA ray traverses cells and asks the
26.62 game-side collision-shape collector for precise boxes. A source audio
update could run every 50 ms and spend up to 448 source raycasts; at a 120 FPS
game rate, the old time-based schedule still allowed roughly 20 source passes
per second. Each ray may visit many voxels, so the collector work scales with
both the number of casts and the number of crossed cells. Room measurement has
a separate budget and is not changed by this patch.

The collector route is intentionally preserved for partial blocks. Unknown or
failed shape reads still use the existing conservative fallback; the patch does
not turn stairs, slabs, doors, fences, or trapdoors into assumed full-cube
collision shapes.

## Changes in this patch

- **Source workload cap while shapes are enabled:** maximum source raycasts per
  update is reduced from 448 to 192. The existing 48-cast auxiliary reserve is
  preserved; the primary partition becomes 144 casts.
- **Source update cadence:** the per-source pass interval changes from 50 ms to
  100 ms while `Voxel Shapes` is enabled (20 Hz to 10 Hz). Solid-only mode
  remains at 448 casts / 50 ms.
- **DDA hot-loop cleanup:** feature/provider pointers are snapshotted once per
  ray, and the 8-box scratch array is allocated once per ray rather than
  value-initialized on every voxel step.
- **Shape-cache clock cleanup:** the monotonic timestamp is read once in
  `beginQueryFrame()` instead of calling `steady_clock::now()` for each crossed
  voxel. Cache age and frame-epoch behavior remain intact.
- **Budget safety:** the caller-supplied limit is clamped to the established
  448-cast hard maximum. A denied/incomplete source measurement continues to
  be deferred by the existing fail-closed path.

The theoretical *maximum source-cast rate* changes from
`448 / 0.05 = 8,960 casts/s` to `192 / 0.10 = 1,920 casts/s`, about **78.6%
less source-ray allowance per second** while shapes are on. This is a budget
ceiling calculation, not a measured FPS improvement. Actual ray counts depend
on active sources, visibility, and path searches. Room-probe work is separate
and unchanged.

## Build for 1.26.62.1 / LeviLauncher

Use an Android NDK toolchain and build the Newer Support library:

```sh
cmake -S . -B build-android-2662 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-28 \
  -DANDROID_STL=c++_static \
  -DCMAKE_BUILD_TYPE=Release \
  -DSPZR_BUILD_ANDROID_MOD=ON \
  -DSPZR_BUILD_TESTS=OFF \
  -DSPZR_NEWER_SUPPORT=ON \
  -DSPZR_TARGET_2670=OFF

cmake --build build-android-2662 --target SPZR --parallel
```

The expected output name is `libSPZR_NewerSupport.so`. Do **not** set
`SPZR_TARGET_2670=ON`; that selects the separate experimental 26.70 target and
its different runtime gates.

## Validation performed for this patch

Host Release configuration with `SPZR_NEWER_SUPPORT=ON` completed. These
focused host tests passed:

- `source_ray_budget_test`
- `shape_dda_differential_test`
- `block_shape_boxes_test`
- `newer_support_2660_test`

`FmodSourceOcclusion.cpp` also compiled as a host test translation unit. An
Android build and an on-device FPS benchmark were not possible in this
container because no Android NDK/device is available. Measure FPS and inspect
runtime logs on the 26.62.1 device before treating the improvement as confirmed.
