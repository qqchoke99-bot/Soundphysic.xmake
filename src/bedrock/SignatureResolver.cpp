// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "bedrock/SignatureResolver.hpp"

#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "bedrock/Arm64Prologue.hpp"
#include "spzr/Log.hpp"

namespace sprbedrock::memory {
namespace {

struct PatternByte {
    uint8_t value{0};
    uint8_t mask{0};   // 0 = wildcard, 0xF0/0x0F = nibble mask, 0xFF = exact
};

struct Pattern {
    std::vector<PatternByte> bytes;
    std::size_t keyOffset{0};  // start of the longest exact run
    std::size_t keySize{0};
};

int hexNibble(char ch) noexcept {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

// Parses "? ? ? A9 ..." patterns. Accepts full-byte wildcards ("?") and nibble
// masks ("F?"), and tolerates the "??" spelling. Returns an empty pattern on a
// malformed token so callers can report it instead of scanning with garbage.
Pattern compile(std::string_view text) {
    Pattern out;
    std::size_t pos = 0;
    while (pos < text.size()) {
        while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) ++pos;
        if (pos >= text.size()) break;
        const std::size_t start = pos;
        while (pos < text.size() && text[pos] != ' ' && text[pos] != '\t') ++pos;
        const std::string_view token = text.substr(start, pos - start);
        if (token == "?" || token == "??") {
            out.bytes.push_back(PatternByte{});
            continue;
        }
        if (token.size() % 2 != 0 || token.size() > 2) return Pattern{};
        uint8_t value = 0, mask = 0;
        for (std::size_t i = 0; i < token.size(); ++i) {
            const char ch = token[i];
            const auto shift = static_cast<uint8_t>((1 - (i & 1)) * 4);
            if (ch == '?') continue;
            const int digit = hexNibble(ch);
            if (digit < 0) return Pattern{};
            value |= static_cast<uint8_t>(digit << shift);
            mask |= static_cast<uint8_t>(0xF << shift);
        }
        out.bytes.push_back(PatternByte{value, mask});
    }
    if (out.bytes.empty()) return Pattern{};

    // Anchor on the longest exact run (capped at 8 bytes: 8 exact bytes are
    // already unique in practice and keep the search memchr-driven). Ties prefer
    // the later run, because a prologue pattern's tail is the distinctive half.
    std::size_t bestStart = 0, bestSize = 0;
    for (std::size_t i = 0; i < out.bytes.size();) {
        if (out.bytes[i].mask != 0xFF) {
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < out.bytes.size() && out.bytes[j].mask == 0xFF) ++j;
        const std::size_t size = (j - i) < 8 ? (j - i) : 8;
        const std::size_t start = j - size;
        if (size > bestSize || (size == bestSize && start > bestStart)) {
            bestStart = start;
            bestSize = size;
        }
        i = j;
    }
    out.keyOffset = bestStart;
    out.keySize = bestSize;
    return out;
}

bool matchesAt(const uint8_t* data, const Pattern& pattern) noexcept {
    for (std::size_t i = 0; i < pattern.bytes.size(); ++i) {
        const PatternByte& byte = pattern.bytes[i];
        if (byte.mask == 0) continue;
        if ((data[i] & byte.mask) != byte.value) return false;
    }
    return true;
}

// A [begin,end) byte range that the kernel reports as mapped and readable.
struct ReadableRange {
    const uint8_t* begin{nullptr};
    const uint8_t* end{nullptr};
    bool executable{false};
};

bool moduleMatches(const dl_phdr_info* info, std::string_view moduleName) {
    if (info == nullptr || info->dlpi_name == nullptr) return false;
    const std::string_view name(info->dlpi_name);
    if (moduleName.empty()) return name.empty();
    const std::size_t pos = name.rfind(moduleName);
    if (pos == std::string_view::npos) return false;
    if (pos > 0 && name[pos - 1] != '/' && name[pos - 1] != '!') return false;
    return pos + moduleName.size() == name.size();
}

// Reads /proc/self/maps and keeps all kernel-verified readable virtual spans.
// dl_iterate_phdr already owns module identity (segBegin..segEnd); maps verifies
// page readability without dropping APK-direct mappings (split_config.arm64_v8a.apk)
// or COW/mprotect-split pages inside an executable PT_LOAD segment.
std::vector<ReadableRange> allReadableRanges() {
    std::vector<ReadableRange> ranges;
    FILE* f = std::fopen("/proc/self/maps", "re");
    if (f == nullptr) return ranges;

    char line[1024];
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        if (std::sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3) continue;
        if (perms[0] != 'r' || hi <= lo) continue; // PROT_NONE guard holes skipped
        const bool isExec = perms[2] == 'x';
        ranges.push_back(ReadableRange{reinterpret_cast<const uint8_t*>(lo),
                                       reinterpret_cast<const uint8_t*>(hi), isExec});
    }
    std::fclose(f);
    return ranges;
}

bool clipToMapped(uintptr_t begin, uintptr_t end, const std::vector<ReadableRange>& ranges,
                  uintptr_t* outBegin, uintptr_t* outEnd) noexcept {
    for (const ReadableRange& r : ranges) {
        const auto rlo = reinterpret_cast<uintptr_t>(r.begin);
        const auto rhi = reinterpret_cast<uintptr_t>(r.end);
        const uintptr_t lo = begin > rlo ? begin : rlo;
        const uintptr_t hi = end < rhi ? end : rhi;
        if (lo < hi) {
            *outBegin = lo;
            *outEnd = hi;
            return true;
        }
    }
    return false;
}

// Emits EVERY readable sub-range of [begin,end) rather than stopping at the first
// VMA. Adjacent readable VMAs inside the same PT_LOAD (e.g. a single hooked COW
// page splitting a 280 MB .text segment) are coalesced so signatures before, inside,
// across, and after the split all resolve; PROT_NONE and unmapped holes remain gaps.
std::size_t appendClippedRanges(uintptr_t begin, uintptr_t end,
                                const std::vector<ReadableRange>& ranges,
                                bool isExec,
                                std::vector<ReadableRange>& out) {
    if (end <= begin) return 0;
    const std::size_t startIndex = out.size();
    std::size_t totalBytes = 0;
    for (const ReadableRange& r : ranges) {
        const auto rlo = reinterpret_cast<uintptr_t>(r.begin);
        const auto rhi = reinterpret_cast<uintptr_t>(r.end);
        if (rhi <= begin) continue;
        if (rlo >= end) continue;
        const uintptr_t lo = begin > rlo ? begin : rlo;
        const uintptr_t hi = end < rhi ? end : rhi;
        if (hi <= lo) continue;
        const auto* loPtr = reinterpret_cast<const uint8_t*>(lo);
        const auto* hiPtr = reinterpret_cast<const uint8_t*>(hi);
        if (out.size() > startIndex && out.back().end == loPtr) {
            out.back().end = hiPtr;
        } else {
            out.push_back(ReadableRange{loPtr, hiPtr, isExec});
        }
        totalBytes += static_cast<std::size_t>(hi - lo);
    }
    return totalBytes;
}

// [begin,end) spans that are safe to read: either PF_X segments (code) or, when
// `wantExecutable` is false, every readable PT_LOAD.
std::vector<ReadableRange> segmentsFor(std::string_view moduleName, bool wantExecutable,
                                       ScanReport* report) {
    const std::vector<ReadableRange> readable = allReadableRanges();
    std::vector<ReadableRange> out;

    struct Ctx {
        std::string_view module;
        const std::vector<ReadableRange>* readable{nullptr};
        std::vector<ReadableRange>* out{nullptr};
        ScanReport* report{nullptr};
        bool wantExecutable{false};
    } ctx{moduleName, &readable, &out, report, wantExecutable};

    dl_iterate_phdr([](dl_phdr_info* info, size_t, void* data) -> int {
        auto* c = static_cast<Ctx*>(data);
        if (!moduleMatches(info, c->module)) return 0;
        if (c->report != nullptr) c->report->moduleFound = true;
        const uintptr_t base = static_cast<uintptr_t>(info->dlpi_addr);
        for (int i = 0; i < info->dlpi_phnum; ++i) {
            const ElfW(Phdr)& ph = info->dlpi_phdr[i];
            if (ph.p_type != PT_LOAD) continue;
            if (c->report != nullptr) ++c->report->segments;
            if ((ph.p_flags & PF_R) == 0) continue; // never read an unreadable segment
            const bool isExec = (ph.p_flags & PF_X) != 0;
            if (c->report != nullptr && isExec) ++c->report->executableSegments;
            if (c->wantExecutable && !isExec) continue;

            const uintptr_t segBegin = base + static_cast<uintptr_t>(ph.p_vaddr);
            const uintptr_t segEnd = segBegin + static_cast<uintptr_t>(ph.p_memsz);
            if (segEnd <= segBegin) continue;

            std::size_t mappedBytes = 0;
            if (c->readable->empty()) {
                c->out->push_back(ReadableRange{reinterpret_cast<const uint8_t*>(segBegin),
                                                reinterpret_cast<const uint8_t*>(segEnd), isExec});
                mappedBytes = static_cast<std::size_t>(segEnd - segBegin);
            } else {
                mappedBytes = appendClippedRanges(segBegin, segEnd, *c->readable, isExec, *c->out);
            }
            if (mappedBytes == 0) continue;

            if (c->report != nullptr) {
                ++c->report->readableSegments;
                c->report->bytesScanned += mappedBytes;
                if (isExec) c->report->bytesExecutable += mappedBytes;
                if (isExec && mappedBytes < static_cast<std::size_t>(segEnd - segBegin))
                    ++c->report->partiallyMappedExecSegments;
            }
        }
        return 1; // one object is enough
    }, &ctx);
    return out;
}

// Counts and records the first hit of one pattern across the ranges. The clamp is
// the crash fix: `limit` is the last start offset whose full width still fits
// inside the range.
std::uintptr_t findIn(const std::vector<ReadableRange>& ranges, const Pattern& pattern,
                      std::size_t* hitCount) noexcept {
    if (pattern.bytes.empty() || pattern.keySize == 0) return 0;
    const std::size_t width = pattern.bytes.size();
    std::uintptr_t first = 0;
    std::size_t hits = 0;

    for (const ReadableRange& range : ranges) {
        const std::size_t size = static_cast<std::size_t>(range.end - range.begin);
        if (size < width) continue;
        const std::size_t limit = size - width;
        const uint8_t* const data = range.begin;
        const uint8_t first_byte = pattern.bytes[pattern.keyOffset].value;
        std::size_t i = 0;
        while (i <= limit + pattern.keyOffset) {
            const void* hit = std::memchr(data + i, first_byte, limit + pattern.keyOffset - i + 1);
            if (hit == nullptr) break;
            i = static_cast<std::size_t>(static_cast<const uint8_t*>(hit) - data);
            if (i >= pattern.keyOffset) {
                const std::size_t base = i - pattern.keyOffset;
                if (matchesAt(data + base, pattern)) {
                    ++hits;
                    if (first == 0) first = reinterpret_cast<std::uintptr_t>(data + base);
                }
            }
            ++i;
        }
    }
    if (hitCount != nullptr) *hitCount = hits;
    return first;
}

// --- Anchor fallback -------------------------------------------------------
// Core bytes of OG 1.26.52 ClientInstance::update: MRS x25,TPIDR_EL0 / MOV x19,x0 / MOV w20,w1.
constexpr std::uint8_t kAnchorCore[] = {
    0x59, 0xD0, 0x3B, 0xD5, 0xF3, 0x03, 0x00, 0xAA, 0xF4, 0x03, 0x01, 0x2A};
constexpr std::size_t kAnchorCoreSize = sizeof(kAnchorCore);

#if defined(SPZR_NEWER_SUPPORT)
// Structural fallback for 1.26.60 / 1.26.62+ `bool ClientInstance::update(bool, bool)`:
//   [STR Dd,[SP,#-N]! / SUB SP,SP,#N] + callee-save STPs + ADD/MOV X29,SP,#imm +
//   SUB SP,SP,#big(>=0x180) + MRS Xc,TPIDR_EL0 + {MOV Wa,W2, MOV Wb,W1, MOV Xd,X0,
//   canary LDR/STUR, LDR Xv,[X0]} in any scheduler order (rejecting sret X8, 64-bit
//   X1/X2, and >=4-arg X3/W3). Also rewinds cleanly across 4 B..20 B inline-hook stubs.
SignatureMatch anchorTwoBoolUpdateIn(const std::vector<ReadableRange>& ranges,
                                     AnchorDiagnostic* diagnostics,
                                     std::size_t maxDiagnostics) noexcept {
    std::vector<AnchorDiagnostic> accepted;
    std::size_t reported = 0;

    for (const ReadableRange& range : ranges) {
        const std::size_t size = static_cast<std::size_t>(range.end - range.begin);
        if (size < 64u) continue;
        const uint8_t* const data = range.begin;
        const auto rangeBegin = reinterpret_cast<std::uintptr_t>(data);
        const auto rangeEnd = rangeBegin + size;
        auto readWordAt = [&](std::uintptr_t addr, std::uint32_t& out) noexcept -> bool {
            if (addr < rangeBegin || addr + 4u > rangeEnd) return false;
            std::memcpy(&out, reinterpret_cast<const void*>(addr), 4u);
            return true;
        };

        // Scan for `MRS Xc, TPIDR_EL0` (`5? D0 3B D5`) at `i >= 12` with >=40 B tail.
        const std::size_t limit = size - 40u;
        std::size_t i = 12u;
        while (i <= limit) {
            const void* hit = std::memchr(data + i + 1u, 0xD0, limit - i + 1u);
            if (hit == nullptr) break;
            i = static_cast<std::size_t>(static_cast<const uint8_t*>(hit) - data) - 1u;
            if ((i & 3u) != 0u || i < 12u || data[i + 2u] != 0x3Bu || data[i + 3u] != 0xD5u ||
                (data[i] & 0xE0u) != 0x40u) {
                ++i;
                continue;
            }
            const unsigned canaryBase = static_cast<unsigned>(data[i] & 0x1Fu);

            // Immediately preceding pair: `ADD/MOV X29, SP, #imm` + `SUB SP, SP, #big(>=0x180)`.
            std::uint32_t fpInsn = 0, subInsn = 0;
            std::memcpy(&fpInsn, data + i - 8u, 4u);
            std::memcpy(&subInsn, data + i - 4u, 4u);
            if ((fpInsn & 0xFFC003FFu) != 0x910003FDu || (subInsn & 0xFF8003FFu) != 0xD10003FFu) {
                i += 4u;
                continue;
            }
            const std::uint32_t imm12 = (subInsn >> 10) & 0xFFFu;
            const std::uint32_t subBytes = ((subInsn >> 22) & 1u) ? (imm12 << 12) : imm12;
            if (subBytes < 0x180u) {
                i += 4u;
                continue;
            }

            // Inspect up to 10 tail instructions in any Clang post-RA schedule order.
            bool sawX0 = false, sawW1 = false, sawW2 = false;
            bool sawCanaryLdr = false, sawCanaryStore = false, sawVtableLdr = false;
            bool badSig = false;
            int x0SavedReg = -1;
            for (std::size_t k = 1u; k <= 10u && i + k * 4u + 4u <= size; ++k) {
                std::uint32_t w = 0;
                std::memcpy(&w, data + i + k * 4u, 4u);
                if ((w & 0xFC000000u) == 0x94000000u || (w & 0xFFFFFC1Fu) == 0xD63F0000u ||
                    (w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u ||
                    (w & 0x7E000000u) == 0x36000000u) {
                    break;
                }
                if (w == 0xD65F03C0u || (w & 0xFC000000u) == 0x14000000u ||
                    (w & 0xFFFFFC1Fu) == 0xD61F0000u ||
                    (w & 0xFFFFFFE0u) == 0xAA0803E0u || // sret X8
                    (w & 0xFFFFFFE0u) == 0xAA0103E0u || // 64-bit X1
                    (w & 0xFFFFFFE0u) == 0xAA0203E0u || // 64-bit X2
                    (w & 0xFFFFFFE0u) == 0xAA0303E0u || // X3
                    (w & 0xFFFFFFE0u) == 0x2A0303E0u || // W3
                    (w & 0xFFFFFFE0u) == 0xF9400060u) { // [X3]
                    badSig = true;
                    break;
                }
                const unsigned rd = w & 0x1Fu;
                if (rd >= 19u && rd <= 28u) {
                    if ((w & 0xFFFFFFE0u) == 0xAA0003E0u) {
                        sawX0 = true;
                        x0SavedReg = static_cast<int>(rd);
                    } else if ((w & 0xFFFFFFE0u) == 0x2A0103E0u) {
                        sawW1 = true;
                    } else if ((w & 0xFFFFFFE0u) == 0x2A0203E0u) {
                        sawW2 = true;
                    }
                }
                // LDR Xt, [Xcanary, #0x28]
                if ((w & 0xFFFFFFE0u) == (0xF9401400u | (canaryBase << 5))) sawCanaryLdr = true;
                // STUR Xt, [X29, #-simm9] or STR Xt, [SP, #uimm12*8]
                if ((w & 0xFFE00FE0u) == 0xF80003A0u || (w & 0xFFC003E0u) == 0xF90003E0u) {
                    sawCanaryStore = true;
                }
                // LDR Xv, [X0] or LDR Xv, [XsavedThis] (vtable load for ClientInstance calls)
                if ((w & 0xFFFFFFE0u) == 0xF9400000u ||
                    (x0SavedReg >= 0 &&
                     (w & 0xFFFFFFE0u) == (0xF9400000u | (static_cast<unsigned>(x0SavedReg) << 5)))) {
                    sawVtableLdr = true;
                }
            }

            const bool tailOk = !badSig && sawX0 && sawW1 && sawW2 &&
                                sawCanaryLdr && sawCanaryStore && sawVtableLdr;
            if (!tailOk) {
                i += 4u;
                continue;
            }

            // Rewind from `ADD/MOV X29, SP, #imm` at `i - 8` to the true entry
            // (over signed-offset SP saves + STR D/STP/SUB SP opener + PACIASP/BTI,
            // or over an active 4 B..20 B inline-hook detour stub).
            AnchorDiagnostic candidate;
            candidate.tailOk = true;
            std::size_t start = i - 8u;
            std::uint32_t maxSpOff = 0u;
            bool hadOpener = false;
            while (start >= 4u && candidate.storePairs < 16u) {
                std::uint32_t prev = 0;
                std::memcpy(&prev, data + start - 4u, 4u);
                std::uint32_t off = 0;
                if (arm64::decodeSignedOffsetSpStore(prev, off)) {
                    ++candidate.storePairs;
                    if (off > maxSpOff) maxSpOff = off;
                    start -= 4u;
                    continue;
                }
                const std::uint32_t opened = arm64::frameOpeningSpBytes(prev);
                if (opened != 0u && opened >= maxSpOff + 8u) {
                    start -= 4u;
                    hadOpener = true;
                } else if (arm64::isSubSpImm(prev)) {
                    start -= 4u;
                    hadOpener = true;
                }
                break;
            }
            if (hadOpener && start >= 4u) {
                std::uint32_t pad = 0;
                std::memcpy(&pad, data + start - 4u, 4u);
                if (arm64::isPacSp(pad) || arm64::isBtiLandingPad(pad)) {
                    start -= 4u;
                }
            }

            std::uintptr_t entry = 0;
            bool stubRewound = false;
            if (hadOpener && candidate.storePairs >= 2u && candidate.storePairs <= 12u) {
                entry = rangeBegin + start;
            } else if (!hadOpener && candidate.storePairs >= 1u && start >= 4u) {
                const std::uintptr_t midAddr = rangeBegin + start;
                const std::size_t stub =
                    arm64::detectDetourStubBefore(midAddr, maxSpOff, readWordAt);
                if (stub != 0u && start >= stub) {
                    entry = midAddr - stub;
                    stubRewound = true;
                }
            }

            candidate.address = entry;
            candidate.accepted = (entry != 0u);
            candidate.note = candidate.accepted
                                 ? (stubRewound ? "ok-2bool-hooked" : "ok-2bool")
                                 : "mid-prologue-without-opener";
            if (diagnostics != nullptr && reported < maxDiagnostics) {
                diagnostics[reported++] = candidate;
            }
            if (candidate.accepted) accepted.push_back(candidate);
            i += 4u;
        }
    }

    SignatureMatch match;
    if (accepted.size() == 1u) {
        match.address = accepted.front().address;
        match.kind = MatchKind::Anchor;
        match.variant = -1;
        match.hits = 1;
    } else if (accepted.size() > 1u) {
        match.hits = accepted.size();
    }
    return match;
}

// Read-only Itanium C++ ABI RTTI primary-vtable resolver.
RttiVtableMatch rttiPrimaryVtableIn(const std::vector<ReadableRange>& roRanges,
                                    const std::vector<ReadableRange>& dataRanges,
                                    const std::vector<ReadableRange>& execRanges,
                                    std::string_view ztsName) noexcept {
    RttiVtableMatch out;
    if (ztsName.empty() || roRanges.empty() || dataRanges.empty() || execRanges.empty()) {
        return out;
    }

    auto stripTag = [](std::uintptr_t p) noexcept -> std::uintptr_t {
#if defined(__aarch64__)
        return p & 0x00FFFFFFFFFFFFFFULL;
#else
        return p;
#endif
    };
    auto isIdentChar = [](uint8_t c) noexcept -> bool {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
               (c >= 'a' && c <= 'z') || c == '_';
    };
    auto isInExec = [&](std::uintptr_t p) noexcept -> bool {
        const std::uintptr_t u = stripTag(p);
        if (u < 0x10000u || (u & 3u) != 0u) return false;
        for (const ReadableRange& r : execRanges) {
            const auto lo = stripTag(reinterpret_cast<std::uintptr_t>(r.begin));
            const auto hi = stripTag(reinterpret_cast<std::uintptr_t>(r.end));
            if (u >= lo && u + 4u <= hi) return true;
        }
        return false;
    };

    // Step 1: Collect exact NUL-terminated `_ZTS<type>` string addresses.
    const std::size_t need = ztsName.size() + 1u; // include trailing '\0'
    const auto firstCh = static_cast<uint8_t>(ztsName[0]);
    std::vector<std::uintptr_t> ztsAddrs;
    for (const ReadableRange& r : roRanges) {
        const std::size_t sz = static_cast<std::size_t>(r.end - r.begin);
        if (sz < need) continue;
        const uint8_t* const d = r.begin;
        const std::size_t limit = sz - need;
        std::size_t i = 0;
        while (i <= limit) {
            const void* hit = std::memchr(d + i, firstCh, limit - i + 1u);
            if (hit == nullptr) break;
            i = static_cast<std::size_t>(static_cast<const uint8_t*>(hit) - d);
            const bool cleanPrefix = (i == 0u) || !isIdentChar(d[i - 1u]);
            if (cleanPrefix && d[i + ztsName.size()] == 0u &&
                std::memcmp(d + i, ztsName.data(), ztsName.size()) == 0) {
                ztsAddrs.push_back(stripTag(reinterpret_cast<std::uintptr_t>(d + i)));
                if (ztsAddrs.size() > 8u) return out;
            }
            ++i;
        }
    }
    if (ztsAddrs.empty()) return out;

    // Step 2: Locate `_ZTI<type>` structs in readable data (`+0 = typeinfo vptr`, `+8 = __name`).
    std::vector<std::uintptr_t> ztiAddrs;
    for (const ReadableRange& r : dataRanges) {
        auto cur = (reinterpret_cast<std::uintptr_t>(r.begin) + 7u) & ~std::uintptr_t{7u};
        const auto end = reinterpret_cast<std::uintptr_t>(r.end);
        for (; cur + 16u <= end; cur += 8u) {
            std::uintptr_t namePtr = 0;
            std::memcpy(&namePtr, reinterpret_cast<const void*>(cur + 8u), sizeof(namePtr));
            const std::uintptr_t uName = stripTag(namePtr);
            bool matchName = false;
            for (std::uintptr_t z : ztsAddrs) {
                if (uName == z) {
                    matchName = true;
                    break;
                }
            }
            if (!matchName) continue;
            std::uintptr_t tiVptr = 0;
            std::memcpy(&tiVptr, reinterpret_cast<const void*>(cur), sizeof(tiVptr));
            const std::uintptr_t uVptr = stripTag(tiVptr);
            if (uVptr < 0x10000u || (uVptr & 7u) != 0u || isInExec(tiVptr)) continue;
            ztiAddrs.push_back(stripTag(cur));
            if (ztiAddrs.size() > 8u) return out;
        }
    }
    if (ztiAddrs.empty()) return out;

    // Step 3: Locate primary `_ZTV<type>` (`slot[-2] == 0`, `slot[-1] == _ZTI`,
    // `slot[0..3]` in executable segment, and >= 32 mapped slots from `slot[0]`).
    std::uintptr_t foundAddrPoint = 0;
    std::size_t foundSlots = 0;
    std::size_t candidates = 0;
    for (const ReadableRange& r : dataRanges) {
        auto cur = (reinterpret_cast<std::uintptr_t>(r.begin) + 7u) & ~std::uintptr_t{7u};
        const auto end = reinterpret_cast<std::uintptr_t>(r.end);
        // Need `[cur - 8] == offset_to_top(0)`, `[cur] == _ZTI`, `[cur + 8 .. cur + 8 + 32*8]`
        if (cur + 8u + 32u * sizeof(std::uintptr_t) > end) continue;
        cur += 8u;
        for (; cur + 8u + 32u * sizeof(std::uintptr_t) <= end; cur += 8u) {
            std::uintptr_t tiPtr = 0;
            std::memcpy(&tiPtr, reinterpret_cast<const void*>(cur), sizeof(tiPtr));
            const std::uintptr_t uTi = stripTag(tiPtr);
            bool matchTi = false;
            for (std::uintptr_t z : ztiAddrs) {
                if (uTi == z) {
                    matchTi = true;
                    break;
                }
            }
            if (!matchTi) continue;
            std::intptr_t offsetToTop = -1;
            std::memcpy(&offsetToTop, reinterpret_cast<const void*>(cur - 8u), sizeof(offsetToTop));
            if (offsetToTop != 0) continue; // skip secondary base-subobject vtables

            const std::uintptr_t addrPoint = cur + 8u;
            bool headExec = true;
            for (std::size_t s = 0; s < 4u; ++s) {
                std::uintptr_t fn = 0;
                std::memcpy(&fn, reinterpret_cast<const void*>(addrPoint + s * 8u), sizeof(fn));
                if (!isInExec(fn)) {
                    headExec = false;
                    break;
                }
            }
            if (!headExec) continue;

            const std::size_t availSlots =
                static_cast<std::size_t>((end - addrPoint) / sizeof(std::uintptr_t));
            ++candidates;
            foundAddrPoint = addrPoint;
            foundSlots = availSlots < 64u ? availSlots : 64u;
        }
    }

    out.candidates = candidates;
    if (candidates == 1u) {
        out.addressPoint = foundAddrPoint;
        out.readableSlots = foundSlots;
    }
    return out;
}
#endif

SignatureMatch anchorIn(const std::vector<ReadableRange>& ranges, AnchorDiagnostic* diagnostics,
                        std::size_t maxDiagnostics) noexcept {
#if defined(SPZR_NEWER_SUPPORT)
    // Try the verified 1.26.60 / 1.26.62+ 2-bool `ClientInstance::update(bool, bool)`
    // anchor first; fall back to the 1-bool anchor only if zero 2-bool candidates exist.
    const SignatureMatch twoBool = anchorTwoBoolUpdateIn(ranges, diagnostics, maxDiagnostics);
    if (twoBool || twoBool.hits > 1u) return twoBool;
#endif
    std::vector<AnchorDiagnostic> accepted;
    std::size_t reported = 0;

    for (const ReadableRange& range : ranges) {
        const std::size_t size = static_cast<std::size_t>(range.end - range.begin);
        if (size < kAnchorCoreSize + 32) continue;
        const uint8_t* const data = range.begin;
        const std::size_t limit = size - kAnchorCoreSize;
        std::size_t i = 0;
        while (i <= limit) {
            const void* hit = std::memchr(data + i, kAnchorCore[0], limit - i + 1);
            if (hit == nullptr) break;
            i = static_cast<std::size_t>(static_cast<const uint8_t*>(hit) - data);
            if (std::memcmp(data + i, kAnchorCore, kAnchorCoreSize) != 0) {
                ++i;
                continue;
            }

            AnchorDiagnostic candidate;
            candidate.tailOk = (i + kAnchorCoreSize + 16 <= size) &&
                               data[i + kAnchorCoreSize + 3] == 0xF9 &&
                               data[i + kAnchorCoreSize + 7] == 0xF8 &&
                               data[i + kAnchorCoreSize + 11] == 0xF9 &&
                               data[i + kAnchorCoreSize + 15] == 0xF9;

            // Frame setup within the 16 bytes before the core, then walk back over
            // the store pairs and the opening SUB SP, SP, #imm to the real entry.
            // If another mod's 16B/20B detour stub already overwrote the opening
            // 4..5 pairs of a 5..6-pair prologue, only 1..2 pairs remain ahead of
            // `MOV X29, SP`; accept 1 surviving pair only when immediately preceded
            // by a verified AArch64 detour stub so unhooked 1-pair functions stay
            // rejected.
            std::uintptr_t entry = 0;
            bool precededByHookStub = false;
            for (std::size_t back = 4; back <= 16; back += 4) {
                if (i < back + 4) break;
                const std::size_t ins = i - back;
                if (data[ins + 3] == 0x91 && data[ins] == 0xFD && (data[ins + 1] & 0x03) == 0x03) {
                    std::size_t start = ins;
                    while (start >= 4 &&
                           (data[start - 1] == 0xA9 || data[start - 1] == 0x6D)) {
                        ++candidate.storePairs;
                        start -= 4;
                    }
                    const bool hadSubSp =
                        start >= 4 && data[start - 1] == 0xD1 && (data[start - 3] & 0x03) == 0x03;
                    if (hadSubSp) start -= 4; // SUB SP, SP, #imm opens the prologue
                    entry = reinterpret_cast<std::uintptr_t>(data + start);
                    if (!hadSubSp && candidate.storePairs == 1 && start >= 16) {
                        std::uint32_t firstWord = 0;
                        std::memcpy(&firstWord, data + start, sizeof(firstWord));
                        std::uint32_t spOff = 0;
                        if (arm64::decodeSignedOffsetSpStore(firstWord, spOff)) {
                            const auto rangeBegin = reinterpret_cast<std::uintptr_t>(data);
                            const auto rangeEnd = rangeBegin + size;
                            const std::size_t stub = arm64::detectDetourStubBefore(
                                entry, spOff,
                                [&](std::uintptr_t addr, std::uint32_t& out) noexcept {
                                    if (addr < rangeBegin || addr + 4 > rangeEnd) return false;
                                    std::memcpy(&out, reinterpret_cast<const void*>(addr), 4);
                                    return true;
                                });
                            precededByHookStub = (stub >= 16u);
                        }
                    }
                    break;
                }
            }

            candidate.address = entry;
            const bool enoughPairs =
                (candidate.storePairs >= 2 && candidate.storePairs <= 12) ||
                (candidate.storePairs == 1 && precededByHookStub);
            candidate.accepted = entry != 0 && candidate.tailOk && enoughPairs;
            candidate.note = candidate.accepted ? "ok"
                            : (!candidate.tailOk ? "tail-mismatch"
                                                 : (entry == 0 ? "no-frame-setup" : "odd-prologue"));
            if (diagnostics != nullptr && reported < maxDiagnostics) diagnostics[reported++] = candidate;
            if (candidate.accepted) accepted.push_back(candidate);
            ++i;
        }
    }

    SignatureMatch match;
    // Ambiguity means refusal: hooking the wrong function crashes the game.
    if (accepted.size() == 1) {
        match.address = accepted.front().address;
        match.kind = MatchKind::Anchor;
        match.variant = -1;
        match.hits = 1;
    }
    return match;
}

} // namespace

SignatureMatch resolveSignatureVariants(const char* const* variants, std::size_t count,
                                        std::string_view moduleName) noexcept {
    SignatureMatch match;
    if (variants == nullptr || count == 0) return match;

    // Code first: every known pattern targets a function body.
    const std::vector<ReadableRange> ranges = segmentsFor(moduleName, true, nullptr);
    for (std::size_t i = 0; i < count; ++i) {
        if (variants[i] == nullptr) continue;
        const Pattern pattern = compile(variants[i]);
        if (pattern.bytes.empty()) {
            SPZR_LOGW("signature variant {} failed to parse; skipped", i);
            continue;
        }
        std::size_t hits = 0;
        const std::uintptr_t address = findIn(ranges, pattern, &hits);
        if (address == 0) continue;
        if (hits > 1) {
            // Several hits mean the pattern is not specific enough for this build.
            // Keep the count so the caller can report it, and keep looking at the
            // narrower variants rather than guessing.
            match.hits = hits;
            continue;
        }
        match.address = address;
        match.kind = i == 0 ? MatchKind::Primary : MatchKind::Variant;
        match.variant = static_cast<int>(i);
        match.hits = 1;
        return match;
    }
    return match;
}

SignatureMatch resolveSignatureEx(std::string_view pattern, std::string_view moduleName) noexcept {
    const char* variants[1] = {pattern.data()};
    // std::string_view is not null-terminated in general, so copy it.
    const std::string owned(pattern);
    variants[0] = owned.c_str();
    return resolveSignatureVariants(variants, 1, moduleName);
}

std::uintptr_t resolveSignature(std::string_view pattern, std::string_view moduleName) noexcept {
    return resolveSignatureEx(pattern, moduleName).address;
}

SignatureMatch resolveByAnchor(std::string_view moduleName, AnchorDiagnostic* diagnostics,
                               std::size_t maxDiagnostics) noexcept {
    const std::vector<ReadableRange> ranges = segmentsFor(moduleName, true, nullptr);
    return anchorIn(ranges, diagnostics, maxDiagnostics);
}

#if defined(SPZR_NEWER_SUPPORT)
RttiVtableMatch resolveRttiPrimaryVtable(std::string_view moduleName,
                                         std::string_view ztsName) noexcept {
    if (ztsName.empty()) return {};
    const std::vector<ReadableRange> readable = allReadableRanges();
    std::vector<ReadableRange> roRanges;
    std::vector<ReadableRange> dataRanges;
    std::vector<ReadableRange> execRanges;

    struct Ctx {
        std::string_view module;
        const std::vector<ReadableRange>* readable{nullptr};
        std::vector<ReadableRange>* ro{nullptr};
        std::vector<ReadableRange>* data{nullptr};
        std::vector<ReadableRange>* exec{nullptr};
    } ctx{moduleName, &readable, &roRanges, &dataRanges, &execRanges};

    dl_iterate_phdr([](dl_phdr_info* info, size_t, void* raw) -> int {
        auto* c = static_cast<Ctx*>(raw);
        if (!moduleMatches(info, c->module)) return 0;
        const uintptr_t base = static_cast<uintptr_t>(info->dlpi_addr);
        for (int i = 0; i < info->dlpi_phnum; ++i) {
            const ElfW(Phdr)& ph = info->dlpi_phdr[i];
            if (ph.p_type != PT_LOAD || (ph.p_flags & PF_R) == 0) continue;
            const uintptr_t segBegin = base + static_cast<uintptr_t>(ph.p_vaddr);
            const uintptr_t segEnd = segBegin + static_cast<uintptr_t>(ph.p_memsz);
            if (segEnd <= segBegin) continue;
            const bool isExec = (ph.p_flags & PF_X) != 0;
            const bool isWrite = (ph.p_flags & PF_W) != 0;
            std::vector<ReadableRange>* bucket =
                isExec ? c->exec : (isWrite ? c->data : c->ro);
            if (c->readable->empty()) {
                bucket->push_back(ReadableRange{reinterpret_cast<const uint8_t*>(segBegin),
                                                reinterpret_cast<const uint8_t*>(segEnd), isExec});
            } else {
                (void)appendClippedRanges(segBegin, segEnd, *c->readable, isExec, *bucket);
            }
        }
        return 0;
    }, &ctx);

    // If a future linker merges .rodata into .text (`--no-rosegment`), include exec as fallback.
    RttiVtableMatch m = rttiPrimaryVtableIn(roRanges, dataRanges, execRanges, ztsName);
    if (!m && m.candidates == 0u && !dataRanges.empty() && !execRanges.empty()) {
        m = rttiPrimaryVtableIn(execRanges, dataRanges, execRanges, ztsName);
    }
    return m;
}
#endif

#if defined(SPZR_NEWER_SUPPORT)
std::string mappedModulePath(std::string_view moduleName) {
    struct Ctx {
        std::string_view module;
        std::string path;
    } ctx{moduleName, {}};
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* raw) -> int {
            auto* c = static_cast<Ctx*>(raw);
            if (info == nullptr || info->dlpi_name == nullptr) return 0;
            if (!moduleMatches(info, c->module)) return 0;
            c->path.assign(info->dlpi_name);
            return 1;
        },
        &ctx);
    return ctx.path;
}

std::uintptr_t mappedModuleBase(std::string_view moduleName) noexcept {
    struct Ctx {
        std::string_view module;
        std::uintptr_t base{0};
    } ctx{moduleName, 0};
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* raw) -> int {
            auto* c = static_cast<Ctx*>(raw);
            if (info == nullptr || info->dlpi_name == nullptr) return 0;
            if (!moduleMatches(info, c->module)) return 0;
            c->base = static_cast<std::uintptr_t>(info->dlpi_addr);
            return 1;
        },
        &ctx);
    return ctx.base;
}

std::string parseBedrockVersionFromPath(std::string_view path) {
    // The launcher stores each installed build under `Minecraft_<version>`.
    constexpr std::string_view kMarker = "Minecraft_";
    const std::size_t start = path.find(kMarker);
    if (start == std::string_view::npos) return {};
    std::size_t pos = start + kMarker.size();
    std::string out;
    for (; pos < path.size(); ++pos) {
        const char ch = path[pos];
        const bool digitOrDot = (ch >= '0' && ch <= '9') || ch == '.';
        if (digitOrDot) {
            out.push_back(ch);
            continue;
        }
        break;
    }
    while (!out.empty() && out.back() == '.') out.pop_back();
    return out;
}
#endif

ScanReport scanDiagnostics(std::string_view pattern, std::string_view moduleName) noexcept {
    ScanReport report;
    report.patternBytes = compile(pattern).bytes.size();
    (void)segmentsFor(moduleName, false, &report);
    return report;
}

#if defined(SPZR_HOST_TEST)
namespace detail {
bool clipToMappedTest(uintptr_t begin, uintptr_t end,
                      const std::pair<uintptr_t, uintptr_t>* ranges, std::size_t count,
                      uintptr_t* outBegin, uintptr_t* outEnd) noexcept {
    std::vector<ReadableRange> mapped;
    mapped.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
        mapped.push_back(ReadableRange{reinterpret_cast<const uint8_t*>(ranges[i].first),
                                       reinterpret_cast<const uint8_t*>(ranges[i].second), false});
    return clipToMapped(begin, end, mapped, outBegin, outEnd);
}

std::size_t clipAllMappedTest(uintptr_t begin, uintptr_t end,
                              const std::pair<uintptr_t, uintptr_t>* ranges,
                              std::size_t count,
                              std::pair<uintptr_t, uintptr_t>* outSpans,
                              std::size_t maxOut) noexcept {
    std::vector<ReadableRange> mapped;
    mapped.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
        mapped.push_back(ReadableRange{reinterpret_cast<const uint8_t*>(ranges[i].first),
                                       reinterpret_cast<const uint8_t*>(ranges[i].second), true});
    std::vector<ReadableRange> clipped;
    (void)appendClippedRanges(begin, end, mapped, true, clipped);
    const std::size_t written = clipped.size() < maxOut ? clipped.size() : maxOut;
    for (std::size_t i = 0; i < written && outSpans != nullptr; ++i) {
        outSpans[i] = {reinterpret_cast<uintptr_t>(clipped[i].begin),
                       reinterpret_cast<uintptr_t>(clipped[i].end)};
    }
    return clipped.size();
}

std::uintptr_t scanRanges(const unsigned char* const* begins, const std::size_t* sizes,
                          std::size_t count, std::string_view pattern) noexcept {
    const Pattern compiled = compile(pattern);
    if (compiled.bytes.empty()) return 0;
    std::vector<ReadableRange> ranges;
    for (std::size_t i = 0; i < count; ++i) {
        if (begins[i] == nullptr) continue;
        ranges.push_back(ReadableRange{begins[i], begins[i] + sizes[i], true});
    }
    return findIn(ranges, compiled, nullptr);
}

std::uintptr_t anchorRanges(const unsigned char* const* begins, const std::size_t* sizes,
                            std::size_t count, AnchorDiagnostic* diagnostics,
                            std::size_t maxDiagnostics) noexcept {
    std::vector<ReadableRange> ranges;
    for (std::size_t i = 0; i < count; ++i) {
        if (begins[i] == nullptr) continue;
        ranges.push_back(ReadableRange{begins[i], begins[i] + sizes[i], true});
    }
    return anchorIn(ranges, diagnostics, maxDiagnostics).address;
}

SignatureMatch scanVariantsRanges(const unsigned char* const* begins, const std::size_t* sizes,
                                  std::size_t rangeCount, const char* const* variants,
                                  std::size_t variantCount) noexcept {
    SignatureMatch match;
    if (variants == nullptr || variantCount == 0) return match;
    std::vector<ReadableRange> ranges;
    for (std::size_t i = 0; i < rangeCount; ++i) {
        if (begins[i] == nullptr) continue;
        ranges.push_back(ReadableRange{begins[i], begins[i] + sizes[i], true});
    }
    for (std::size_t i = 0; i < variantCount; ++i) {
        if (variants[i] == nullptr) continue;
        const Pattern pattern = compile(variants[i]);
        if (pattern.bytes.empty()) continue;
        std::size_t hits = 0;
        const std::uintptr_t address = findIn(ranges, pattern, &hits);
        if (address == 0) continue;
        if (hits > 1) {
            match.hits = hits;
            continue;
        }
        match.address = address;
        match.kind = i == 0 ? MatchKind::Primary : MatchKind::Variant;
        match.variant = static_cast<int>(i);
        match.hits = 1;
        return match;
    }
    return match;
}

#if defined(SPZR_NEWER_SUPPORT)
RttiVtableMatch rttiPrimaryVtableRanges(
    const unsigned char* const* roBegins, const std::size_t* roSizes, std::size_t roCount,
    const unsigned char* const* dataBegins, const std::size_t* dataSizes, std::size_t dataCount,
    const unsigned char* const* execBegins, const std::size_t* execSizes, std::size_t execCount,
    std::string_view ztsName) noexcept {
    auto build = [](const unsigned char* const* b, const std::size_t* s, std::size_t n,
                    bool isExec) {
        std::vector<ReadableRange> v;
        for (std::size_t i = 0; i < n; ++i) {
            if (b != nullptr && s != nullptr && b[i] != nullptr && s[i] > 0u) {
                v.push_back(ReadableRange{b[i], b[i] + s[i], isExec});
            }
        }
        return v;
    };
    return rttiPrimaryVtableIn(build(roBegins, roSizes, roCount, false),
                               build(dataBegins, dataSizes, dataCount, false),
                               build(execBegins, execSizes, execCount, true),
                               ztsName);
}
#endif
} // namespace detail
#endif

} // namespace sprbedrock::memory
