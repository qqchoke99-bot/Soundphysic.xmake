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
// Core bytes of ClientInstance::update: MRS xN,TPIDR_EL0 / MOV x19,x0 / MOV w20,w1.
// In OG 1.26.52 xN is fixed to x25 (0x59); in Newer Support (1.26.60+, Clang 19+)
// xN accepts any callee-saved x16..x31 (`0x50..0x5F`; verified x23 = 0x57 @ 0x09b6ed98
// with unique accepted.size() == 1 across all 342 MiB of 1.26.60 libminecraftpe.so).
constexpr std::uint8_t kAnchorCore[] = {
    0x59, 0xD0, 0x3B, 0xD5, 0xF3, 0x03, 0x00, 0xAA, 0xF4, 0x03, 0x01, 0x2A};
constexpr std::size_t kAnchorCoreSize = sizeof(kAnchorCore);

SignatureMatch anchorIn(const std::vector<ReadableRange>& ranges, AnchorDiagnostic* diagnostics,
                        std::size_t maxDiagnostics) noexcept {
    std::vector<AnchorDiagnostic> accepted;
    std::size_t reported = 0;

    for (const ReadableRange& range : ranges) {
        const std::size_t size = static_cast<std::size_t>(range.end - range.begin);
        if (size < kAnchorCoreSize + 32) continue;
        const uint8_t* const data = range.begin;
        const std::size_t limit = size - kAnchorCoreSize;
        std::size_t i = 0;
        while (i <= limit) {
#if defined(SPZR_NEWER_SUPPORT)
            const void* hit = std::memchr(data + i + 1, kAnchorCore[1], limit - i + 1);
            if (hit == nullptr) break;
            i = static_cast<std::size_t>(static_cast<const uint8_t*>(hit) - data) - 1;
            if ((data[i] & 0xF0u) != 0x50u ||
                std::memcmp(data + i + 1, kAnchorCore + 1, kAnchorCoreSize - 1) != 0) {
                ++i;
                continue;
            }
#else
            const void* hit = std::memchr(data + i, kAnchorCore[0], limit - i + 1);
            if (hit == nullptr) break;
            i = static_cast<std::size_t>(static_cast<const uint8_t*>(hit) - data);
            if (std::memcmp(data + i, kAnchorCore, kAnchorCoreSize) != 0) {
                ++i;
                continue;
            }
#endif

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
} // namespace detail
#endif

} // namespace sprbedrock::memory
