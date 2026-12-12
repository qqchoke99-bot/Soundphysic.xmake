# Original Java acoustics on Bedrock: initial investigation

Status: research and design only; no runtime, mod loader, or Java audio layer is integrated. No build or tests were performed. The goal is to use original SPP/SPR Java code where feasible, not to claim that translating algorithms to C++ satisfies this goal.

## Sources examined

- Zalith Launcher 2 `main`, `ZalithLauncher/src/main/jni/jre_launcher.c`: dynamically loads `libjli.so`, resolves `JLI_Launch`, and exposes a JNI launcher entry point. Its launcher is designed to run Minecraft Java on Android. Its use of desktop Java launch machinery is not evidence that an additional desktop JVM can safely coexist in the LeviLauncher Bedrock process. Source: https://github.com/ZalithLauncher/ZalithLauncher2/blob/main/ZalithLauncher/src/main/jni/jre_launcher.c . The repository identifies GPL-3.0; check the actual files and dependencies before reuse.
- SPP `Master` includes a `versions/1.20.1-forge` target configured for Minecraft 1.20.1 and Forge 47.4.0. Its source tree uses conditional version directives; the generated target is not necessarily identical to the unprocessed tree. `RaycastingHelper` imports Minecraft `Level`, `ClipContext`, `BlockState`, `Vec3`, `AABB` and `VoxelShape`. `OpenALEffectsHandler` uses LWJGL OpenAL/EFX and Minecraft client classes. Its sound-system mixin targets Minecraft Java's `SoundEngine`. See https://github.com/FalseMSP/SoundPhysicsPerfected and its MIT license.
- SPR `outdated/1.20.1`: the inspected branch declares Java 17 and uses a `SoundEngine` mixin for startup and per-source updates. Its Forge build declares additional dependencies, including optional integrations; do not introduce or enable Simple Voice Chat. See https://github.com/henkelmax/sound-physics-remastered/tree/outdated/1.20.1 and its license.

## Bridge boundary and unknowns

1. Runtime isolation: separately hosted desktop Java 17 may be more appropriate than a second VM in the Bedrock process, but Android process/service, storage, launch permissions, memory, lifecycle, distribution and communication need verification. ART cannot be assumed to execute unmodified desktop Forge JARs. Starting a second runtime, JNI ownership, signals and shutdown require platform validation. No launcher integration is currently implemented.
2. Original unmodified mods depend on Forge, mixin injection points and Minecraft Java classes, not only mathematical routines. Forge alone does not supply a running `SoundEngine` or world. Two possibilities to evaluate, not claims of availability: (a) a legally obtained Java game runtime hosted separately with substantial state synchronization, or (b) a compatibility environment implementing the exact Java contracts and events used by selected original classes. Option (b) may require wrapper/adaptor or transformed mod entry points and therefore cannot be called a completely unchanged full Forge environment. Vanilla Java code distribution/licensing must be checked separately; do not bundle proprietary game binaries or guessed mappings.
3. World bridge: Bedrock queries are game-thread-affine and bounded. Java-side calls must not access live Bedrock state from the audio thread; a bounded request queue or immutable snapshot must include availability, generation/region, coordinates, material IDs, collision geometry only when verified, and explicit unknown states. Never interpret a failed or stale query as an unobstructed ray.
4. Audio bridge: OpenAL source IDs and context state are not portable handles across contexts or processes. Route parameters or approved PCM through an explicit boundary; do not pass Java OpenAL handles to SPZR. Independent SPR/SPP resources must observe existing per-source wet authorization and not duplicate dry signal. Six-send limits, resource lifetimes and fallback behavior require design.
5. Safety and scope: separate SPP Reec is not yet wired; current SPP-derived helper is diagnostic only. Current partial-voxel box helper is not wired to a verified Bedrock collision API. No separate SPP echo has been established. The user's preference is original Java code; third-party licenses, resources and attribution must remain intact.

## Next concrete investigation

Inventory calls actually reached by the 1.20.1 Forge versions (loader entry, mixins, world queries, config and OpenAL) and identify a narrow original Java class that can be called without Minecraft classes. Compare in-process vs separate-process Java deployment against LeviLauncher constraints before implementation. No claim of compatibility until a no-audio proof of concept and device tests validate lifecycle and failure handling. No build or CI without user approval.

## Source details inspected (read-only)

- Zalith snapshot `2be71e06489c0c1b0b91b8160163f6f460946c10` declares a JVM service in an Android `:jvm` process and a game activity in `:game`. Its native JRE launcher loads and calls `JLI_Launch`. This is evidence of its process separation, not evidence that the Bedrock host grants a mod permission to add that service or start the runtime.
- SPP snapshot `05c598e53c8eb4a212d1ea825d232e502543fccd`: `calculateEnhancedReverb()` is embedded in `RaycastingHelper`, which imports Minecraft classes and accesses shared ray statistics. It is not a freestanding method ready to load with only a JVM. The simple `ReverbConstants` and `LegacyReverb` classes are largely standalone, but neither demonstrates the actual reverb computation; `EnhancedReverbData` is a data holder with a Lombok annotation. A useful proof of unchanged reverb logic requires satisfying or isolating the containing class and its dependencies, not merely loading the enum/constants.
- Correction to earlier discussion: the inspected SPP enhanced EFX handler computes and sets `AL_EAXREVERB_ECHO_TIME` and `AL_EAXREVERB_ECHO_DEPTH`, so it does have echo controls within its EAX reverb effect. This is not evidence of a separate OpenAL `AL_EFFECT_ECHO` slot. It also sets early/late gains and delays. The conditional source must still be checked against its actual 1.20.1 target.
- SPR `outdated/1.20.1` snapshot `d3904addf5a2279bbe3470f36e1f3814a647d526`: the SoundEngine mixin initializes audio on Java's `loadLibrary`, captures source metadata in `play`, and schedules moving-sound processing through the Java channel handle. An unmodified mixin requires the matching target class and injection locations; directly launching Forge beside Bedrock does not make those hooks observe FMOD sources.

These observations were obtained via GitHub read APIs; no files from the external repositories were copied into the product, no GitHub Actions were triggered and no build was run.

## Source-only Java probe started

`tools/java-bridge/src/spzr/bridge/OriginalSppProbe.java` is an unbuilt Java 17
prototype that loads the original SPP JAR supplied separately and can read its
legacy mode enum and echo bounds. This only tests a class-loading boundary; it
cannot execute SPP's room calculation or load Forge, access Bedrock, or produce
audio. A trusted JAR is required: class loaders do not sandbox code. No SPP or
SPR JARs or upstream source files are included. See `tools/java-bridge/README.md`.

## LeviLauncher source inspection

The public `LiteLDev/LeviLauncher-Android` repository's README describes native
`.so` mod loading. Its main application manifest includes a Minecraft foreground
service; the inspected manifest does not itself document an externally callable
Forge or desktop-Java runtime API. This is a limited source inspection, not proof
that a user's particular launcher version or plugin cannot support one. Current
source reference `9f69371cea4beb6124c66b1ca4abe12310291300`:
https://github.com/LiteLDev/LeviLauncher-Android . Zalith's `:jvm` service exists
in a different Android application; an explicitly supported cross-app interface
still needs to be identified. Do not attempt to bypass Android app isolation.

`tools/java-bridge/audit_mod_jar.py` is a source-only, no-execution static Java
class constant-pool inventory for a locally supplied mod JAR. It reports Minecraft,
Forge, mixin and LWJGL OpenAL references, not a complete dependency graph: string
reflection, mixin metadata, obfuscation and dynamically generated classes can be
missed. It has not been run or tested and is not a launcher or compatibility layer.

## Connecting C++ and Java: concrete paths

* **Same-process Android JNI.** The checked-in preloader API
  `third_party/preloader/include/pl/Mod.hpp` exposes `ModContext::javaVm()` to a
  mod. This is a JavaVM handle for the launcher's Android runtime, not evidence
  of a desktop Java 17 VM. A native worker obtains its own `JNIEnv` by attaching
  to that VM, detaches only if it attached itself, and never shares `JNIEnv`
  across threads. Java classes need Android-compatible packaging and a class
  loader; calling `FindClass` on an arbitrary attached native thread cannot be
  assumed to find app classes. JNI references have local/global lifetimes and
  pending exceptions must be handled. Never call Java or block on game/audio
  real-time callbacks. `tools/java-bridge/native/NativeLink.cpp` and
  `NativeLink.java` show a bounded Java-to-C++-to-Java byte-array copy, isolated
  from SPZR. They are source only and do not create a JVM or load SPP/SPR.
* **Zalith desktop Java process.** Zalith's `jre_launcher.c` uses `dlopen` and
  `JLI_Launch`; that mechanism boots desktop Java within its own launcher
  process. A VM pointer or JNI reference cannot be shared across processes. A
  cooperating launcher/helper and bounded IPC are required; Android app
  isolation and process lifetime must be respected. No public cross-app entry
  point has been established by the inspection to date. The current framed
  snapshot code models messages, not an implemented channel.
* **Game and audio engines.** Neither JNI nor IPC supplies Minecraft Java Level,
  block states, Forge lifecycle/mixins, LWJGL context or Bedrock FMOD sources.
  Existing snapshot producer cannot verify non-solid air or partial shapes.
  Original audio calls need a same-context implementation or a separately
  designed effect/PCM bridge; OpenAL IDs are context/process local. Any result
  must still pass SPZR's per-source wet authorization. Do not make the JNI probe
  active in production as if it solved those dependencies.

These paths have not been compiled, executed or device-tested. JAR loading is
not a sandbox. Do not redistribute proprietary Minecraft components.

### Original engine API boundary

Source inspection confirms SPR's `SoundPhysics.init` calls `setupEFX`, which
asks LWJGL for the current OpenAL context/device and allocates auxiliary slots,
then obtains `Minecraft.getInstance()`. SPP `RaycastingHelper` imports `Level`,
`BlockState`, `ClipContext`, `VoxelShape`, sound instances and player APIs and
creates worker pools. Supplying snapshot bytes alone does not satisfy those
classes or make their direct OpenAL calls control Bedrock's FMOD. A real bridge
needs exact class/member descriptors and lifecycle behavior, not just similar
C++ functions. The local JAR inventory now reports constant-pool method and
field descriptors as well as classes. This is still static and incomplete; no
mod JAR was loaded or run and mapping/obfuscation must be resolved separately.
