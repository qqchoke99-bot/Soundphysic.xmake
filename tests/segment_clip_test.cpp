// Pins the segment-clipping rule that the signature scanner depends on.
//
// Device report that cost a release:
//
//   PT_LOAD=7, readable=5, exec=2, scanned=12729 KiB, execScanned=4 KiB,
//   ClientInstanceUpdate=0x0, BlockSolid=0x0
//
// Two executable segments were counted, and almost none of their bytes were scanned,
// so every signature missed and the log read like an ordinary "pattern not found".
//
// The old code scanned a segment only if its whole p_memsz span sat inside a single
// /proc/self/maps entry, and discarded it otherwise. Any ELF whose last PT_LOAD ends
// in .bss fails that test: p_memsz runs past the last file-backed page. Clipping to
// the mapped part is the correct behaviour, and this test states it directly.

#include <cstdio>
#include <utility>

#include "bedrock/SignatureResolver.hpp"

using sprbedrock::memory::detail::clipToMappedTest;

namespace {

int failures = 0;

void expect(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "[clip] FAILED: %s\n", what);
        ++failures;
    }
}

}  // namespace

int main() {
    // The real shape of the bug: a segment whose p_memsz extends past its last mapped
    // page. The mapped part must be scanned; the tail must simply not be read.
    {
        const std::pair<uintptr_t, uintptr_t> mapped[] = {{0x1000, 0x9000}};
        uintptr_t begin = 0, end = 0;
        const bool ok = clipToMappedTest(0x1000, 0x12000, mapped, 1, &begin, &end);
        expect(ok, "a partially mapped segment must still be scanned");
        expect(begin == 0x1000, "clipped start must stay at the segment start");
        expect(end == 0x9000, "clipped end must stop at the last mapped byte");
    }

    // Several maps entries: the segment spans a gap between two of them. The first
    // overlapping entry is used, which is what the scanner wants (it scans each range
    // separately anyway).
    {
        const std::pair<uintptr_t, uintptr_t> mapped[] = {{0x2000, 0x4000}, {0x8000, 0xC000}};
        uintptr_t begin = 0, end = 0;
        const bool ok = clipToMappedTest(0x1000, 0xA000, mapped, 2, &begin, &end);
        expect(ok, "a segment overlapping the first map must be clipped to it");
        expect(begin == 0x2000 && end == 0x4000, "clip must follow the first overlap");
    }

    // Fully contained: unchanged.
    {
        const std::pair<uintptr_t, uintptr_t> mapped[] = {{0x1000, 0x9000}};
        uintptr_t begin = 0, end = 0;
        const bool ok = clipToMappedTest(0x2000, 0x3000, mapped, 1, &begin, &end);
        expect(ok && begin == 0x2000 && end == 0x3000, "a fully mapped segment is unchanged");
    }

    // No overlap at all: skipped, which is correct and must not be reported as scanned.
    {
        const std::pair<uintptr_t, uintptr_t> mapped[] = {{0x1000, 0x2000}};
        uintptr_t begin = 0, end = 0;
        expect(!clipToMappedTest(0x5000, 0x6000, mapped, 1, &begin, &end),
               "an unmapped segment must be skipped");
    }

    // The old behaviour, stated as a failing case: the whole span is NOT contained, so
    // an all-or-nothing check would discard it. The clipped result must not be empty.
    {
        const std::pair<uintptr_t, uintptr_t> mapped[] = {{0x1000, 0x9000}};
        uintptr_t begin = 0, end = 0;
        clipToMappedTest(0x1000, 0x12000, mapped, 1, &begin, &end);
        expect((end - begin) > 0, "clipping must never yield an empty scan range here");
    }

    if (failures == 0) std::printf("[clip] segment clipping behaviour verified\n");
    return failures == 0 ? 0 : 1;
}
