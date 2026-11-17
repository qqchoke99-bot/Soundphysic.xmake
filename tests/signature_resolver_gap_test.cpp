// Regression test for the on-device SIGSEGV/SEGV_ACCERR at 0x6f4004e000.
//
// libminecraftpe.so maps its PT_LOAD segments as a chain like
//
//     ... r-x [ executable ] --- [ PROT_NONE guard ] r-- [ rodata ] ...
//
// The old scanner took one [base, base+size) range and compared byte by byte,
// starting comparisons up to patternLen-1 bytes before the end of the range. That
// walk stepped off the end of the executable segment straight into the guard hole
// and faulted. This test rebuilds that exact geometry in memory: a readable page
// whose contents end precisely at a page boundary, followed by a PROT_NONE page.

#include "bedrock/SignatureResolver.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using sprbedrock::memory::detail::scanRanges;

bool scan(const std::vector<const unsigned char*>& begins,
          const std::vector<std::size_t>& sizes, std::string_view pattern,
          std::uintptr_t& hit) {
    hit = scanRanges(begins.data(), sizes.data(), begins.size(), pattern);
    return hit != 0;
}

} // namespace

int main() {
    const long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return 1;
    const std::size_t size = static_cast<std::size_t>(page);

    auto* region = static_cast<unsigned char*>(
        mmap(nullptr, size * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (region == MAP_FAILED) {
        std::fprintf(stderr, "mmap failed\n");
        return 1;
    }
    // The guard page is inaccessible, exactly like the hole after libminecraftpe's
    // last r-x segment.
    if (mprotect(region + size, size, PROT_NONE) != 0) {
        std::fprintf(stderr, "mprotect failed\n");
        return 1;
    }

    std::memset(region, 0x11, size);
    // Prefix trap: the final 3 bytes of the readable page are the head of the
    // needle, so an unclamped loop would start comparing at size-3 and read past
    // the boundary.
    const std::string prefixTrap = "\x59\xD0\x3B";
    std::memcpy(region + size - prefixTrap.size(), prefixTrap.data(), prefixTrap.size());

    const std::string needleText = "59 D0 3B D5 F3 03 00 AA";

    // 1 + 2: the needle is not fully present, so no match may be reported, and the
    // scan must return rather than crash.
    std::uintptr_t hit = 0;
    if (scan({region}, {size}, needleText, hit)) {
        std::fprintf(stderr, "scanner reported a match across the PROT_NONE hole at %p\n",
                     reinterpret_cast<void*>(hit));
        return 1;
    }

    // 3: a needle fully inside the page is still found, so the clamp did not
    // disable matching.
    // Built byte-wise on purpose: a string literal starting with \x00 is empty.
    static const unsigned char planted[] = {0x00, 0x11, 0x22, 0x59, 0xD0,
                                            0x3B, 0xD5, 0xF3, 0x03, 0x00,
                                            0xAA, 0x00};
    std::memcpy(region + size / 2, planted, sizeof(planted));
    if (!scan({region}, {size}, needleText, hit)) {
        std::fprintf(stderr, "scanner missed a needle fully inside the range\n");
        return 1;
    }
    const auto expected = reinterpret_cast<std::uintptr_t>(region + size / 2 + 3);
    if (hit != expected) {
        std::fprintf(stderr, "wrong match address: got %p expected %p\n",
                     reinterpret_cast<void*>(hit), reinterpret_cast<void*>(expected));
        return 1;
    }

    // 4: wildcards match the same site ("?" and "??" are single wildcard bytes).
    if (!scan({region}, {size}, "? ? ? D5 F3 03 00 AA", hit) || hit != expected) {
        std::fprintf(stderr, "wildcard pattern did not match the planted site\n");
        return 1;
    }

    // 5: a needle split across two *separate* readable ranges must not match:
    // segments are scanned independently, never as one span.
    auto* second = static_cast<unsigned char*>(
        mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (second == MAP_FAILED) return 1;
    std::memset(second, 0x11, size);
    // Clear the needle planted in step 3 so this check cannot match it again.
    std::memset(region, 0x11, size);
    std::memcpy(region + size - 4, "\x59\xD0\x3B\xD5", 4);
    std::memcpy(second, "\xF3\x03\x00\xAA", 4);
    if (scan({region, second}, {size, size}, needleText, hit)) {
        std::fprintf(stderr, "scanner matched across two independent ranges\n");
        return 1;
    }

    // 6: a malformed pattern is rejected instead of scanning with garbage.
    if (scan({region}, {size}, "ZZ QQ", hit)) {
        std::fprintf(stderr, "malformed pattern was accepted\n");
        return 1;
    }

    // 7 + 8: real-module smoke checks. Resolving inside this very executable must
    // either find something or return 0, never fault, and an empty module name (the
    // main executable's dlpi_name) must be tolerated.
    (void)sprbedrock::memory::resolveSignature("de ad be ef de ad be ef", "");
    (void)sprbedrock::memory::resolveSignature(needleText, "libc.so.6");

    // 9: a module that does not exist resolves to 0 rather than crashing.
    if (sprbedrock::memory::resolveSignature(needleText, "libdefinitely-not-loaded.so") != 0) {
        std::fprintf(stderr, "unknown module produced a match\n");
        return 1;
    }

    munmap(second, size);
    munmap(region, size * 2);
    std::puts("signature_resolver_gap_test: 9/9 ok");
    return 0;
}
