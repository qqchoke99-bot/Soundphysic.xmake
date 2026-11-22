// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace sprbedrock::memory {

// Own in-process byte-signature scanner.
//
// Two hard requirements learned from on-device crashes:
//  1. Never touch the preloader's resolveSignature/resolveSignatures. The installed
//     libpreloader does not export them in the form these headers declare, and it
//     caches *failed* lookups process-wide, so one early miss silences the mod for
//     the whole session.
//  2. Never scan a single "begin..end" range. libminecraftpe.so maps its
//     executable PT_LOAD segments as a chain like
//         ... r-x [ranges] --- [ranges] r-- ...
//     with PROT_NONE guard holes in between. Reading across a hole is what produced
//     SIGSEGV/SEGV_ACCERR at fault address 0x6f4004e000 (the exact end of the last
//     r-x segment). Each readable segment is scanned independently, and nothing
//     outside a verified-readable range is ever dereferenced.

// How a symbol was located, for logging. Anything other than Primary means the
// build drifted and a fallback saved us; that is worth knowing on device.
enum class MatchKind {
    None,
    Primary,   // variant 0 matched
    Variant,   // a later variant matched (patch build changed the prologue)
    Anchor,    // structural fallback reconstructed the entry point
};

struct SignatureMatch {
    std::uintptr_t address = 0;
    MatchKind kind = MatchKind::None;
    int variant = -1;         // index of the matching variant, -1 for anchor
    std::size_t hits = 0;     // primary-variant hit count (ambiguity signal)

    explicit operator bool() const noexcept { return address != 0; }
};

// Resolution order: variants in order, first unique hit wins. A variant that
// matches more than once is ambiguous and is skipped rather than guessed, because
// hooking the wrong function crashes the game.
SignatureMatch resolveSignatureVariants(const char* const* variants, std::size_t count,
                                        std::string_view moduleName) noexcept;

// Convenience wrapper for the single-pattern case.
SignatureMatch resolveSignatureEx(std::string_view pattern, std::string_view moduleName) noexcept;
std::uintptr_t resolveSignature(std::string_view pattern, std::string_view moduleName) noexcept;

// Structural fallback for ClientInstance::update.
//
// The frame driver's prologue drifts between patch builds (store-pair count, frame
// setup order), so a rigid pattern silently stops matching even though the function
// is unchanged. Its core is stable and distinctive:
//   59 D0 3B D5   MRS x25, TPIDR_EL0   (stack-protector canary load)
//   F3 03 00 AA   MOV x19, x0          (saves `this`)
//   F4 03 01 2A   MOV w20, w1
// A core hit is only accepted when a frame-pointer setup (ADD x29, SP, #imm) sits
// within the 16 bytes before it and the four instructions after the core are the
// expected LDR/STR/LDR/LDR tail. Sibling functions share the core but fail the
// tail. Exactly one qualifying function is required; zero or several is a refusal.
struct AnchorDiagnostic {
    std::uintptr_t address = 0;   // 0 = rejected
    std::size_t storePairs = 0;
    bool tailOk = false;
    bool accepted = false;
    const char* note = "";
};

SignatureMatch resolveByAnchor(std::string_view moduleName,
                               AnchorDiagnostic* diagnostics = nullptr,
                               std::size_t maxDiagnostics = 0) noexcept;

#if defined(SPZR_NEWER_SUPPORT)
// Read-only Itanium C++ ABI RTTI primary-vtable resolver
// (`_ZTS<type> -> _ZTI<type> -> primary _ZTV<type> + 16` where offset_to_top == 0).
// Returns a non-zero addressPoint ONLY when a single unambiguous primary vtable
// is found in the target module's readable data segments.
struct RttiVtableMatch {
    std::uintptr_t addressPoint = 0; // points to slot[0] (`_ZTV + 16`)
    std::size_t readableSlots = 0;   // consecutive mapped slots from slot[0] (capped at 64)
    std::size_t candidates = 0;      // total primary-vtable hits (must be 1 to accept)

    explicit operator bool() const noexcept { return addressPoint != 0; }
};

RttiVtableMatch resolveRttiPrimaryVtable(std::string_view moduleName,
                                         std::string_view ztsName) noexcept;
#endif

// Diagnostics for the "hooks unresolved" path. Without this the mod could only say
// that a pattern missed, not whether the module was even mapped, how many bytes
// were scanned, or how many pattern bytes actually parsed.
struct ScanReport {
    bool moduleFound = false;
    std::size_t segments = 0;          // PT_LOAD segments seen for the module
    std::size_t readableSegments = 0;  // segments that passed the /proc/self/maps check
    std::size_t executableSegments = 0;
    // Executable segments whose p_memsz ran past the mapped pages (the .bss case).
    // Non-zero here with zero bytesExecutable is the exact signature of the scanning
    // bug that made every lookup miss on 1.26.52.
    std::size_t partiallyMappedExecSegments = 0;
    std::size_t bytesScanned = 0;      // readable bytes
    std::size_t bytesExecutable = 0;
    std::size_t patternBytes = 0;      // 0 means the pattern failed to parse
};

ScanReport scanDiagnostics(std::string_view pattern, std::string_view moduleName) noexcept;

#if defined(SPZR_NEWER_SUPPORT)
// Path of the mapped module (e.g. `/data/data/<pkg>/files/minecraft_libs/
// Minecraft_1.26.62.1/arm64/libminecraftpe.so`). Empty when the module is not
// mapped yet. Device investigations needed this twice: the *build* a user is
// actually running (1.26.60 vs 1.26.62) is not inferable from a log otherwise.
std::string mappedModulePath(std::string_view moduleName);

// Load bias (`dlpi_addr`) of the mapped module, i.e. `runtimeAddress - base == RVA`.
// Returns 0 when the module is not mapped.
std::uintptr_t mappedModuleBase(std::string_view moduleName) noexcept;

// Parses the Minecraft Bedrock version out of a runtime library path, e.g.
// `/data/.../Minecraft_1.26.62.1/arm64/libminecraftpe.so` -> `1.26.62.1`.
// Returns an empty string when the path carries no recognizable version.
std::string parseBedrockVersionFromPath(std::string_view path);
#endif

#if defined(SPZR_HOST_TEST)
namespace detail {
// Test seam: scan an explicit list of [begin, begin+size) ranges with the same
// clamp the real scanner uses. Lets the host suite place a range end immediately
// before an mprotect(PROT_NONE) page and prove nothing reads past it.
std::uintptr_t scanRanges(const unsigned char* const* begins, const std::size_t* sizes,
                          std::size_t count, std::string_view pattern) noexcept;
// Clips [begin,end) to the first supplied mapped range that overlaps it. Returns
// false when nothing overlaps. This is the fix for the .bss clipping bug: a segment
// that runs past its mapped pages must contribute the mapped part, not be discarded.
bool clipToMappedTest(uintptr_t begin, uintptr_t end,
                      const std::pair<uintptr_t, uintptr_t>* ranges, std::size_t count,
                      uintptr_t* outBegin, uintptr_t* outEnd) noexcept;
// Collects every readable sub-span of [begin,end), merging adjacent readable VMAs
// (such as COW/hook-split pages inside a single PT_LOAD) while keeping non-adjacent
// spans separated around PROT_NONE/unmapped gaps. Returns number of spans written.
std::size_t clipAllMappedTest(uintptr_t begin, uintptr_t end,
                              const std::pair<uintptr_t, uintptr_t>* ranges,
                              std::size_t count,
                              std::pair<uintptr_t, uintptr_t>* outSpans,
                              std::size_t maxOut) noexcept;

// Same, for the anchor fallback.
std::uintptr_t anchorRanges(const unsigned char* const* begins, const std::size_t* sizes,
                            std::size_t count, AnchorDiagnostic* diagnostics,
                            std::size_t maxDiagnostics) noexcept;

// Same as resolveSignatureVariants, against explicit test buffers.
SignatureMatch scanVariantsRanges(const unsigned char* const* begins, const std::size_t* sizes,
                                  std::size_t rangeCount, const char* const* variants,
                                  std::size_t variantCount) noexcept;

#if defined(SPZR_NEWER_SUPPORT)
// Same as resolveRttiPrimaryVtable, against explicit rodata/data/exec test spans.
RttiVtableMatch rttiPrimaryVtableRanges(
    const unsigned char* const* roBegins, const std::size_t* roSizes, std::size_t roCount,
    const unsigned char* const* dataBegins, const std::size_t* dataSizes, std::size_t dataCount,
    const unsigned char* const* execBegins, const std::size_t* execSizes, std::size_t execCount,
    std::string_view ztsName) noexcept;
#endif
} // namespace detail
#endif

// Detour entry points live with the hook engine; re-exported so a caller that only
// needs signature scanning still gets one include.
#include "bedrock/InlineHook.hpp"

} // namespace sprbedrock::memory
