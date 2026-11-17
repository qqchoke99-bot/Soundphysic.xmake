#pragma once

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <string>

namespace sprz::diag {

// Automatic diagnostic log, written next to the mod so it can be read on the device
// without a cable: <modRoot>/sprz-log.txt, with the previous run kept as
// sprz-log.prev.txt.
//
// Design rules, all learned the hard way:
//  * Every SPRZ_LOG* line is teed here, so nothing depends on a logcat filter or a
//    cable. Lines are formatted with fmt semantics ({}), the same as the preloader
//    logger.
//  * Nothing in this file may fail the mod. Any file problem disables only the file
//    sink; the console sink keeps working.
//  * No formatting, allocation or disk I/O from the audio/mixer thread. The DSP
//    callbacks never log for that reason; everything here is called from the mod's
//    own threads.
//  * The file is buffered and flushed on a timer, and the very first lines of a
//    session are flushed immediately so a hard crash still leaves the beginning of
//    the story behind.

void setDirectory(std::string modRootDir);
bool fileEnabled();
void shutdown();

// Session header: version, build information and the environment the mod is
// actually running in. Called once from the mod's load().
void openSession(const char* version, const char* targetMinecraft);

// The tee target behind SPRZ_LOG*.
void logPrint(const char* level, const char* message);

// Drains the buffer to disk when the flush interval has elapsed. Cheap and safe to
// call from any mod-owned thread; returns true when it actually wrote.
void flushIfDue() noexcept;

// Writes a state table: feature toggles, hook state, scan results, FMOD/EFX status,
// buffer counters. Safe from any thread (reads atomics only).
void dumpState(const char* reason);

} // namespace sprz::diag
