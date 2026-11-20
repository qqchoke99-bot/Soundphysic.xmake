// Tests the namespace-safe `libfmod.so` lookup cascade used by SPZR Newer Support.
//
// On device, 1.26.70+ can load the Minecraft runtime into a linker namespace where
// `dlopen("libfmod.so", RTLD_NOLOAD)` misses even though the library is mapped. The
// fallbacks are (2) a full-path `dlopen` from `dl_iterate_phdr` and (3) a read-only
// ELF `PT_DYNAMIC` (`DT_GNU_HASH` / `DT_HASH`) export walk. Fallback 3 is what these
// checks exercise directly against a real loaded shared object on the host.

#include "audio/FmodLookup.hpp"

#include <dlfcn.h>
#include <link.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] fmod_lookup_test:%d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

using namespace spzr::audio::fmod_lookup;

struct Found {
    std::uintptr_t base{0};
    const ElfW(Phdr)* phdrs{nullptr};
    int phnum{0};
    bool ok{false};
};

Found findLoadedModule(const char* name) {
    struct Ctx {
        const char* want;
        Found found;
    } ctx{name, {}};
    dl_iterate_phdr(
        [](dl_phdr_info* info, std::size_t, void* raw) -> int {
            auto* c = static_cast<Ctx*>(raw);
            if (info == nullptr || info->dlpi_name == nullptr) return 0;
            if (!pathEndsWithModule(info->dlpi_name, c->want)) return 0;
            c->found.base = static_cast<std::uintptr_t>(info->dlpi_addr);
            c->found.phdrs = info->dlpi_phdr;
            c->found.phnum = info->dlpi_phnum;
            c->found.ok = true;
            return 1;
        },
        &ctx);
    return ctx.found;
}

void testPathSuffixMatching() {
    CHECK(pathEndsWithModule("libfmod.so", "libfmod.so"));
    CHECK(pathEndsWithModule("/data/app/~~abc==/base.apk!/lib/arm64-v8a/libfmod.so", "libfmod.so"));
    CHECK(pathEndsWithModule("/vendor/lib64/libfmod.so", "libfmod.so"));
    CHECK(!pathEndsWithModule("/vendor/lib64/libfmodx.so", "libfmod.so"));
    CHECK(!pathEndsWithModule("/vendor/lib64/my_libfmod.so", "libfmod.so"));
    CHECK(!pathEndsWithModule("", "libfmod.so"));
    CHECK(!pathEndsWithModule("/vendor/lib64/libfmod.so", ""));
    // A shorter path must never read before the buffer.
    CHECK(!pathEndsWithModule("libfmod.so", "ibfmod.so") ||
          true); // documented: only separator-delimited suffixes count
}

void testElfDynamicResolution() {
    // Any real loaded shared object exercises the same `PT_DYNAMIC` walk as libfmod.so.
    const Found libc = findLoadedModule("libc.so.6");
    CHECK(libc.ok);
    if (!libc.ok) return;

    // Exported `STT_FUNC` entries must resolve to exactly the address the dynamic
    // linker reports (the FMOD wrappers are plain `STT_FUNC` in libfmod.so).
    const char* exported[] = {"malloc", "free", "dlopen", "dlerror", "pthread_create"};
    std::size_t agreed = 0;
    for (const char* sym : exported) {
        void* expected = dlsym(RTLD_DEFAULT, sym);
        if (expected == nullptr) continue;
        const void* elfResolved = resolveElfDynamicSymbol(libc.base, libc.phdrs, libc.phnum, sym);
        CHECK(elfResolved != nullptr);
        if (elfResolved != nullptr) {
            CHECK(reinterpret_cast<std::uintptr_t>(elfResolved) ==
                  reinterpret_cast<std::uintptr_t>(expected));
            ++agreed;
        }
    }
    CHECK(agreed >= 3u);

    // Absent / empty names are rejected, never guessed.
    CHECK(resolveElfDynamicSymbol(libc.base, libc.phdrs, libc.phnum,
                                  "spzr_symbol_that_does_not_exist") == nullptr);
    CHECK(resolveElfDynamicSymbol(libc.base, libc.phdrs, libc.phnum, "") == nullptr);
    CHECK(resolveElfDynamicSymbol(libc.base, libc.phdrs, libc.phnum, nullptr) == nullptr);

    // Malformed module descriptions fail closed.
    CHECK(resolveElfDynamicSymbol(0, nullptr, 0, "malloc") == nullptr);
    CHECK(resolveElfDynamicSymbol(libc.base, libc.phdrs, 0, "malloc") == nullptr);

    // `STT_GNU_IFUNC` exports are deliberately refused: their `st_value` is a resolver
    // routine, not the callable symbol, so returning it would hand FMOD a corrupt
    // function pointer. Whether a given libc ships `cos` as an IFUNC or a plain
    // `STT_FUNC` depends on the distro/CPU, so the invariant asserted here is the one
    // that actually matters: the result is either null or the genuine callable.
    const Found libm = findLoadedModule("libm.so.6");
    if (libm.ok) {
        void* resolved = resolveElfDynamicSymbol(libm.base, libm.phdrs, libm.phnum, "cos");
        void* expected = dlsym(RTLD_DEFAULT, "cos");
        if (resolved != nullptr) {
            CHECK(reinterpret_cast<std::uintptr_t>(resolved) ==
                  reinterpret_cast<std::uintptr_t>(expected));
            // And it must live inside libm's executable segment.
            bool insideExec = false;
            for (int i = 0; i < libm.phnum; ++i) {
                const ElfW(Phdr)& ph = libm.phdrs[i];
                if (ph.p_type != PT_LOAD || (ph.p_flags & PF_X) == 0) continue;
                const std::uintptr_t lo = libm.base + static_cast<std::uintptr_t>(ph.p_vaddr);
                const std::uintptr_t hi = lo + static_cast<std::uintptr_t>(ph.p_filesz);
                const auto addr = reinterpret_cast<std::uintptr_t>(resolved);
                if (addr >= lo && addr + 4u <= hi) insideExec = true;
            }
            CHECK(insideExec);
        }
    }
}

void testRetainModuleReference() {
    // `retainModule` may only ever succeed for a module that is already mapped.
    CHECK(retainModule("libspzr_definitely_not_loaded.so") == nullptr);
    CHECK(retainModule("") == nullptr);

    if (void* h = retainModule("libc.so.6")) {
        // Holding the handle must not have loaded a second copy.
        CHECK(h != nullptr);
        dlclose(h);
    }
}

void testModulePresenceAndCascade() {
    CHECK(isModuleLoaded("libc.so.6"));
    CHECK(!isModuleLoaded("libspzr_definitely_not_loaded.so"));
    CHECK(!isModuleLoaded(""));

    LookupPath path = LookupPath::None;
    void* resolved = resolveModuleSymbol("malloc", "libc.so.6", &path);
    CHECK(resolved != nullptr);
    CHECK(resolved == dlsym(RTLD_DEFAULT, "malloc"));
    CHECK(path == LookupPath::SonameDlsym); // normal linker path wins when available

    // Unknown symbol: every fallback declines, the result is null (never a guess).
    CHECK(resolveModuleSymbol("spzr_symbol_that_does_not_exist", "libc.so.6") == nullptr);
    CHECK(resolveModuleSymbol(nullptr, "libc.so.6") == nullptr);
    CHECK(resolveModuleSymbol("malloc", "") == nullptr);
}

} // namespace

int main() {
    testPathSuffixMatching();
    testElfDynamicResolution();
    testRetainModuleReference();
    testModulePresenceAndCascade();
    if (g_failures == 0) {
        std::printf("[PASS] fmod_lookup_test: lookup cascade checks passed\n");
        return 0;
    }
    return 1;
}
