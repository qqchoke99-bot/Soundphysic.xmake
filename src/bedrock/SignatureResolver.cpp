#include "bedrock/SignatureResolver.hpp"

#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "sprz/Log.hpp"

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
    const char* name = info->dlpi_name;
    const size_t nameLen = std::strlen(name);
    if (nameLen < moduleName.size()) return false;
    return std::string_view(name + (nameLen - moduleName.size()), moduleName.size()) == moduleName;
}

// Reads /proc/self/maps and keeps only readable ranges belonging to `module`.
// This is the cross-check on top of the PT_LOAD walk: it proves the range we are
// about to read is really mapped, not merely described by the program headers.
std::vector<ReadableRange> readableRangesFor(std::string_view moduleName, bool executableOnly) {
    std::vector<ReadableRange> ranges;
    FILE* f = std::fopen("/proc/self/maps", "re");
    if (f == nullptr) return ranges;

    char line[512];
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        if (std::sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3) continue;
        if (perms[0] != 'r') continue; // PROT_NONE guard holes are skipped here
        const bool isExec = perms[2] == 'x';
        if (executableOnly && !isExec) continue;
        const char* path = std::strchr(line, '/');
        if (path == nullptr) continue;
        size_t trimmed = std::strlen(path);
        while (trimmed > 0 && (path[trimmed - 1] == '\n' || path[trimmed - 1] == '\r')) --trimmed;
        if (trimmed < moduleName.size()) continue;
        if (std::string_view(path + (trimmed - moduleName.size()), moduleName.size()) != moduleName)
            continue;
        ranges.push_back(ReadableRange{reinterpret_cast<const uint8_t*>(lo),
                                       reinterpret_cast<const uint8_t*>(hi), isExec});
    }
    std::fclose(f);
    return ranges;
}

// Clips a segment to the mapped pages that actually back it. Declared in the header
// under SPRZ_HOST_TEST so the host suite can pin the behaviour without an ELF module.
//
// The previous version required the WHOLE segment, including p_memsz, to sit inside a
// single /proc/self/maps entry and discarded the segment otherwise. That is wrong for
// any ELF whose writable PT_LOAD ends in .bss: p_memsz runs past the last file-backed
// page, so no single maps entry contains the whole span and the segment was dropped.
//
// On device this is exactly what happened to the executable segment of
// libminecraftpe.so: the scan reported
//   readable=5, exec=2, scanned=12729 KiB, execScanned=4 KiB,
//   ClientInstanceUpdate=0x0, BlockSolid=0x0
// i.e. it reported the exec segments as present but contributed almost none of their
// bytes, so every signature missed. Clipping is the correct behaviour: the pages that
// are mapped are safe to read, the ones that are not are skipped.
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

// [begin,end) spans that are safe to read: either PF_X segments (code) or, when
// `wantExecutable` is false, every readable PT_LOAD.
std::vector<ReadableRange> segmentsFor(std::string_view moduleName, bool wantExecutable,
                                       ScanReport* report) {
    const std::vector<ReadableRange> readable = readableRangesFor(moduleName, false);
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

            // Scan only the part of the segment that is actually mapped and readable.
            uintptr_t scanBegin = segBegin;
            uintptr_t scanEnd = segEnd;
            if (!c->readable->empty() &&
                !clipToMapped(segBegin, segEnd, *c->readable, &scanBegin, &scanEnd))
                continue;
            if (scanEnd <= scanBegin) continue;

            if (c->report != nullptr) {
                ++c->report->readableSegments;
                c->report->bytesScanned += static_cast<std::size_t>(scanEnd - scanBegin);
                if (isExec) c->report->bytesExecutable += static_cast<std::size_t>(scanEnd - scanBegin);
                // A partially mapped segment is the interesting case for diagnosis:
                // report the share that was actually usable rather than hiding it.
                if (isExec && (scanEnd - scanBegin) < (segEnd - segBegin))
                    ++c->report->partiallyMappedExecSegments;
            }
            c->out->push_back(ReadableRange{reinterpret_cast<const uint8_t*>(scanBegin),
                                            reinterpret_cast<const uint8_t*>(scanEnd), isExec});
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
// Core bytes of ClientInstance::update: MRS x25,TPIDR_EL0 / MOV x19,x0 / MOV w20,w1.
// See the header comment for why this is a safe relaxation.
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
            std::uintptr_t entry = 0;
            for (std::size_t back = 4; back <= 16; back += 4) {
                if (i < back + 4) break;
                const std::size_t ins = i - back;
                if (data[ins + 3] == 0x91 && data[ins] == 0xFD && (data[ins + 1] & 0x03) == 0x03) {
                    std::size_t start = ins;
                    while (start >= 4 && data[start - 1] == 0xA9) {
                        ++candidate.storePairs;
                        start -= 4;
                    }
                    if (start >= 4 && data[start - 1] == 0xD1 && (data[start - 3] & 0x03) == 0x03)
                        start -= 4; // SUB SP, SP, #imm opens the prologue
                    entry = reinterpret_cast<std::uintptr_t>(data + start);
                    break;
                }
            }

            candidate.address = entry;
            candidate.accepted = entry != 0 && candidate.tailOk &&
                                 candidate.storePairs >= 2 && candidate.storePairs <= 12;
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
            SPRZ_LOGW("signature variant {} failed to parse; skipped", i);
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

#if defined(SPRZ_HOST_TEST)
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
} // namespace detail
#endif

} // namespace sprbedrock::memory
