# Original SPP Java probe (experimental, not integrated)

This is a Java 17 source-only proof of concept, not an Android mod, Forge loader,
or working SPP reverb. It expects a separately provided, trusted original SPP JAR.
It does not bundle or translate the SPP source. It has not been compiled or run.

`PING`, `ECHO_BOUNDS`, `MODES` and `QUIT` are the only line commands. The probe
loads original SPP enum/constants classes from the JAR with an isolated class
loader; those classes have no useful reverb calculation by themselves. Minecraft,
Forge, LWJGL, game world access, reverb calculation and live audio are not supplied.
Missing/renamed classes fail with an explicit error, not fabricated data. A JAR can
execute code when initialized: Java class loaders are **not security sandboxes**.
Do not load an untrusted JAR or expose this protocol to an untrusted network.

Next steps: confirm a lawful compatible JAR and 1.20.1 class layout; verify a desktop
Java 17 runtime on the target Android launcher; investigate required Java Minecraft
and Forge APIs for actual original calculations; design bounded, fail-closed world
and audio IPC. No lifecycle integration exists. Loading OpenAL IDs from another
process or bypassing existing source wet-authorization is forbidden by design.

`WorldSnapshot.java` is a separate, unintegrated Java-side prototype for
bounded immutable Bedrock voxel snapshots. It distinguishes unknown/stale data
from air and includes conservative full-voxel ray traversal. It does not replace
Minecraft Java's Level, cannot expose real door collision shapes, and is not
connected to a producer, IPC, SPP, SPR, Forge, or SPZR audio. A source-only test
covers mock open/closed voxels, stale regions and invalid inputs; not run.

`JavaWorldSnapshotWire.hpp` and `SnapshotWire.java` define a matching bounded
big-endian message for native-to-Java snapshots. The Bedrock adapter offers an opt-in bounded capture using its existing solidity callback;
non-solid and unavailable cells are UNKNOWN, not verified air. It does not start a process,
send data, or integrate Java. The native and Java fixture tests are unrun; a
cross-language/device test is still required.

The Bedrock adapter now has an opt-in game-thread snapshot producer, capped at
1024 voxel queries per request. It does not run automatically. Because the current
solid callback cannot establish whether a non-solid cell is loaded or its exact
collision shape, non-solid cells remain UNKNOWN and solid cells are conservative
full-voxel approximations. This is not adequate for normal door propagation and
must not authorize audio. Region epochs and transport are still caller responsibilities;
no Java process or original SPP/SPR mod is connected. Tests remain unrun.

`SnapshotSession` accepts length-prefixed messages from a stream supplied by a
future transport. It rejects malformed, stale, out-of-order and cross-region
snapshots, invalidating prior data on errors. It is **not** a socket server:
transport authentication, bounded I/O timeouts, process lifecycle and cross-language
runtime tests still need implementation. Read on a worker, never on the game or
audio thread. The producer currently sends UNKNOWN for non-solid voxels, so real
Bedrock door openings cannot yet be established. No feature is enabled.

`audit_mod_jar.py` is a static, no-code-execution inventory for a local mod JAR.
It reports direct Java class references in selected API families and explicitly
cannot discover all dynamic/reflection/mixin string dependencies. It is unrun and
untested. It doesn't fetch or redistribute mod binaries.

`NativeLink` and `native/NativeLink.cpp` illustrate JNI in a single process:
Java passes bytes to native code and receives a copy. Both sides must be packaged
and built for the target runtime; this sample is not built, integrated or tested.
Android ART and Zalith's desktop Java VM are different runtimes. JNI does not
itself connect different processes or supply Minecraft/Forge/audio APIs.

`native/SnapshotJni.cpp` is an opt-in same-VM handoff: a caller with a valid
JNI environment and `SnapshotSession` object can pass a framed native snapshot
into Java's fail-closed receiver. It makes a bounded copy and leaves Java
exceptions pending for the caller to handle. It does not attach threads, find or
package Java classes, launch Java 17, or start IPC. The Java 17 snapshot code is
not automatically usable on LeviLauncher's ART: Android-compatible packaging
and language/runtime compatibility still need to be established. This handoff is
not compiled, connected to the Bedrock runtime, or tested.

`JavaSnapshotMailbox.hpp` is an unconnected single-frame native mailbox for a
future game-thread-to-bridge-worker handoff. It bounds backlog, uses a try-lock
for publication, and rejects stale epochs/ticks. A frame already taken by a
worker can outlive world invalidation: the receiver must separately validate its
region and age and invalidate on disconnect. It is not enabled or tested.

`SnapshotTransport.cpp` and `SnapshotStreamPump.java` implement the frame
writer and receiver for a **pre-established authenticated socket**, off the
real-time threads. They do not establish a socket or authenticate a peer; neither
is connected to the launcher. The sender closes nothing: on any failure its
owner must close the stream, because a partial frame cannot be resumed safely.
The receiver invalidates snapshots and closes the socket on failure. Its socket
read timeout is not an absolute frame deadline; real integration needs an
external watchdog to stop slow/trickling peers. These files and their source-only
socketpair check are unbuilt and untested.

`bedrock/JavaSnapshotProducer.hpp` connects the existing game-thread capture to
the bounded mailbox as an explicitly constructed component. Nothing constructs
it in production. An integration must coordinate region/invalidation control
messages with Java, authenticate and manage the connection, and schedule bounded
capture and worker delivery. A taken frame can survive invalidation; Java must
still check epoch and age before use. Source-only checks have not been run.

The source-only stream protocol now includes ordered BEGIN/END world-epoch
control frames and snapshot frames. Java rejects frames for ended or wrong
regions; disconnect/error invalidates the snapshot. This is not authentication,
not an active service, and not permission to use a snapshot for audio. In-flight
work and thread ordering still require coordination by an eventual bridge owner.

The unconnected stream format can also carry bounded listener/source position
updates and source stops (`SPS1`). Java tracks at most 48 opaque source tokens,
checks epoch, sequence, age and finite coordinates, and discards them on failure
or world exit. Tokens must be generated without reuse by the future source owner;
they are not OpenAL IDs, FMOD pointers, or permission to render. The original
mods are not yet consuming these events, and no active FMOD hook publishes them.
