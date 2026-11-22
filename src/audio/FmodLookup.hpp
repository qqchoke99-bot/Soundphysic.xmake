// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

// Namespace-safe, read-only `libfmod.so` presence and export resolver for
// SPZR Newer Support (Minecraft Bedrock 1.26.60 / 1.26.62 / 1.26.70+).
//
// Resolution cascade:
//   1. `dlopen("libfmod.so", RTLD_NOW | RTLD_NOLOAD)` + `dlsym`
//   2. `dl_iterate_phdr` full `dlpi_name` (handles split APK `!/lib/arm64-v8a/libfmod.so`
//      and private runtime paths) + `dlopen(path, RTLD_NOW | RTLD_NOLOAD)` + `dlsym`
//   3. Direct read-only ELF `PT_DYNAMIC` (`DT_GNU_HASH` / SysV `DT_HASH`) lookup in the
//      already-mapped `libfmod.so` image (succeeds even across isolated Bionic classloader
//      linker namespaces where `dlopen(..., RTLD_NOLOAD)` returns null).

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#if defined(__ANDROID__) || defined(__linux__)
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#endif

namespace spzr::audio::fmod_lookup {

inline bool pathEndsWithModule(std::string_view fullPath,
                               std::string_view moduleName) noexcept {
    if (fullPath.empty() || moduleName.empty() || fullPath.size() < moduleName.size()) {
        return false;
    }
    if (fullPath == moduleName) return true;
    const std::size_t pos = fullPath.size() - moduleName.size();
    if (fullPath.substr(pos) != moduleName) return false;
    const char sep = fullPath[pos - 1u];
    return sep == '/' || sep == '!' || sep == '\\';
}

#if defined(__ANDROID__) || defined(__linux__)
namespace detail {

inline std::uint32_t gnuHash(const char* name) noexcept {
    std::uint32_t h = 5381u;
    for (const auto* p = reinterpret_cast<const unsigned char*>(name); *p != 0u; ++p) {
        h = (h << 5) + h + static_cast<std::uint32_t>(*p);
    }
    return h;
}

inline std::uint32_t sysvHash(const char* name) noexcept {
    std::uint32_t h = 0u;
    for (const auto* p = reinterpret_cast<const unsigned char*>(name); *p != 0u; ++p) {
        h = (h << 4) + static_cast<std::uint32_t>(*p);
        const std::uint32_t g = h & 0xF0000000u;
        if (g != 0u) h ^= (g >> 24);
        h &= ~g;
    }
    return h;
}

inline bool rangeInsideReadableLoad(std::uintptr_t base,
                                    const ElfW(Phdr)* phdrs,
                                    int phnum,
                                    std::uintptr_t addr,
                                    std::size_t bytes,
                                    bool requireExec) noexcept {
    if (phdrs == nullptr || phnum <= 0 || addr < 0x1000u) return false;
    if (bytes > 0u && addr + bytes < addr) return false;
    for (int i = 0; i < phnum; ++i) {
        const ElfW(Phdr)& ph = phdrs[i];
        if (ph.p_type != PT_LOAD || (ph.p_flags & PF_R) == 0) continue;
        if (requireExec && (ph.p_flags & PF_X) == 0) continue;
        const std::uintptr_t lo = base + static_cast<std::uintptr_t>(ph.p_vaddr);
        // Only trust file-backed bytes for metadata/code tables (`p_filesz`).
        const std::uintptr_t hi = lo + static_cast<std::uintptr_t>(ph.p_filesz);
        if (hi <= lo) continue;
        if (addr >= lo && addr + bytes <= hi) return true;
    }
    return false;
}

// Normalizes `DT_*` pointers across both Android Bionic (unrelocated `p_vaddr`
// offsets) and Linux glibc (relocated virtual addresses).
inline std::uintptr_t normalizeDynamicPtr(std::uintptr_t base,
                                          const ElfW(Phdr)* phdrs,
                                          int phnum,
                                          std::uintptr_t raw,
                                          std::size_t minBytes) noexcept {
    if (raw == 0u) return 0u;
    if (base != 0u && raw <= UINTPTR_MAX - base) {
        const std::uintptr_t relocated = base + raw;
        if (rangeInsideReadableLoad(base, phdrs, phnum, relocated, minBytes, false)) {
            return relocated;
        }
    }
    if (rangeInsideReadableLoad(base, phdrs, phnum, raw, minBytes, false)) {
        return raw;
    }
    return 0u;
}

inline void* validateSymbolMatch(std::uintptr_t base,
                                 const ElfW(Phdr)* phdrs,
                                 int phnum,
                                 const ElfW(Sym)& sym,
                                 const char* strtab,
                                 std::size_t strsz,
                                 const char* symbolName) noexcept {
    if (sym.st_shndx == SHN_UNDEF || sym.st_value == 0u) return nullptr;
    if (strsz != 0u && sym.st_name >= strsz) return nullptr;
#if UINTPTR_MAX == UINT64_MAX
    const unsigned bind = ELF64_ST_BIND(sym.st_info);
    const unsigned type = ELF64_ST_TYPE(sym.st_info);
#else
    const unsigned bind = ELF32_ST_BIND(sym.st_info);
    const unsigned type = ELF32_ST_TYPE(sym.st_info);
#endif
    if (bind != STB_GLOBAL && bind != STB_WEAK) return nullptr;
    // Accept regular exported functions (`STT_FUNC` or `STT_NOTYPE`); reject IFUNCs.
    if (type != STT_FUNC && type != STT_NOTYPE) return nullptr;
    if (strsz != 0u) {
        const std::size_t maxRem = strsz - sym.st_name;
        const std::size_t wantLen = std::strlen(symbolName);
        if (wantLen + 1u > maxRem) return nullptr;
        if (std::memcmp(strtab + sym.st_name, symbolName, wantLen + 1u) != 0) return nullptr;
    } else if (std::strcmp(strtab + sym.st_name, symbolName) != 0) {
        return nullptr;
    }

    const std::uintptr_t addr = base + static_cast<std::uintptr_t>(sym.st_value);
    if (!rangeInsideReadableLoad(base, phdrs, phnum, addr, 4u, true)) return nullptr;
    return reinterpret_cast<void*>(addr);
}

} // namespace detail

// Directly resolves an exported function symbol from a mapped ELF shared object's
// `PT_DYNAMIC` hash tables without invoking `dlopen`/`dlsym`.
inline void* resolveElfDynamicSymbol(std::uintptr_t base,
                                     const ElfW(Phdr)* phdrs,
                                     int phnum,
                                     const char* symbolName) noexcept {
    if (phdrs == nullptr || phnum <= 0 || symbolName == nullptr || symbolName[0] == '\0') {
        return nullptr;
    }

    const ElfW(Dyn)* dyn = nullptr;
    std::size_t dynCount = 0u;
    for (int i = 0; i < phnum; ++i) {
        const ElfW(Phdr)& ph = phdrs[i];
        if (ph.p_type != PT_DYNAMIC || ph.p_filesz < sizeof(ElfW(Dyn))) continue;
        const std::uintptr_t dynAddr = base + static_cast<std::uintptr_t>(ph.p_vaddr);
        if (!detail::rangeInsideReadableLoad(base, phdrs, phnum, dynAddr,
                                             static_cast<std::size_t>(ph.p_filesz), false)) {
            return nullptr;
        }
        dyn = reinterpret_cast<const ElfW(Dyn)*>(dynAddr);
        dynCount = static_cast<std::size_t>(ph.p_filesz) / sizeof(ElfW(Dyn));
        break;
    }
    if (dyn == nullptr || dynCount == 0u) return nullptr;

    std::uintptr_t rawSymtab = 0u;
    std::uintptr_t rawStrtab = 0u;
    std::uintptr_t rawGnuHash = 0u;
    std::uintptr_t rawSysvHash = 0u;
    std::size_t strsz = 0u;
    std::size_t syment = sizeof(ElfW(Sym));

    for (std::size_t i = 0; i < dynCount; ++i) {
        const ElfW(Dyn)& d = dyn[i];
        if (d.d_tag == DT_NULL) break;
        switch (d.d_tag) {
            case DT_SYMTAB:
                rawSymtab = static_cast<std::uintptr_t>(d.d_un.d_ptr);
                break;
            case DT_STRTAB:
                rawStrtab = static_cast<std::uintptr_t>(d.d_un.d_ptr);
                break;
            case DT_STRSZ:
                strsz = static_cast<std::size_t>(d.d_un.d_val);
                break;
            case DT_SYMENT:
                syment = static_cast<std::size_t>(d.d_un.d_val);
                break;
#if defined(DT_GNU_HASH)
            case DT_GNU_HASH:
                rawGnuHash = static_cast<std::uintptr_t>(d.d_un.d_ptr);
                break;
#endif
            case DT_HASH:
                rawSysvHash = static_cast<std::uintptr_t>(d.d_un.d_ptr);
                break;
            default:
                break;
        }
    }

    if (syment != sizeof(ElfW(Sym))) return nullptr;
    const std::uintptr_t symtabAddr =
        detail::normalizeDynamicPtr(base, phdrs, phnum, rawSymtab, sizeof(ElfW(Sym)));
    const std::uintptr_t strtabAddr =
        detail::normalizeDynamicPtr(base, phdrs, phnum, rawStrtab, strsz > 0u ? strsz : 1u);
    if (symtabAddr == 0u || strtabAddr == 0u) return nullptr;

    const auto* symtab = reinterpret_cast<const ElfW(Sym)*>(symtabAddr);
    const auto* strtab = reinterpret_cast<const char*>(strtabAddr);

    // 1. GNU hash table (`DT_GNU_HASH` — present in libfmod.so & modern Android/Linux ELFs).
    if (rawGnuHash != 0u) {
        const std::uintptr_t ghAddr =
            detail::normalizeDynamicPtr(base, phdrs, phnum, rawGnuHash, 16u);
        if (ghAddr != 0u) {
            const auto* hdr = reinterpret_cast<const std::uint32_t*>(ghAddr);
            const std::uint32_t nbuckets = hdr[0];
            const std::uint32_t symoffset = hdr[1];
            const std::uint32_t bloomSize = hdr[2];
            const std::uint32_t bloomShift = hdr[3];
            if (nbuckets > 0u && nbuckets < (1u << 20) &&
                bloomSize > 0u && (bloomSize & (bloomSize - 1u)) == 0u &&
                bloomShift < (sizeof(ElfW(Addr)) * 8u)) {
                const std::size_t bloomBytes = static_cast<std::size_t>(bloomSize) * sizeof(ElfW(Addr));
                const std::size_t bucketsBytes = static_cast<std::size_t>(nbuckets) * sizeof(std::uint32_t);
                if (detail::rangeInsideReadableLoad(base, phdrs, phnum, ghAddr,
                                                    16u + bloomBytes + bucketsBytes, false)) {
                    const auto* bloom = reinterpret_cast<const ElfW(Addr)*>(ghAddr + 16u);
                    const auto* buckets =
                        reinterpret_cast<const std::uint32_t*>(ghAddr + 16u + bloomBytes);
                    const auto* chains = buckets + nbuckets;

                    constexpr std::uint32_t kElfClassBits =
                        static_cast<std::uint32_t>(sizeof(ElfW(Addr)) * 8u);
                    const std::uint32_t h1 = detail::gnuHash(symbolName);
                    const std::uint32_t h2 = h1 >> bloomShift;
                    const ElfW(Addr) word = bloom[(h1 / kElfClassBits) & (bloomSize - 1u)];
                    const ElfW(Addr) mask =
                        (ElfW(Addr){1} << (h1 % kElfClassBits)) |
                        (ElfW(Addr){1} << (h2 % kElfClassBits));
                    if ((word & mask) == mask) {
                        std::uint32_t idx = buckets[h1 % nbuckets];
                        if (idx >= symoffset) {
                            // Bound iteration against malformed chains.
                            for (std::uint32_t steps = 0; steps < 65536u; ++steps, ++idx) {
                                const auto chainAddr = reinterpret_cast<std::uintptr_t>(
                                    chains + (idx - symoffset));
                                const auto symAddr =
                                    reinterpret_cast<std::uintptr_t>(symtab + idx);
                                if (!detail::rangeInsideReadableLoad(
                                        base, phdrs, phnum, chainAddr, 4u, false) ||
                                    !detail::rangeInsideReadableLoad(
                                        base, phdrs, phnum, symAddr, sizeof(ElfW(Sym)), false)) {
                                    break;
                                }
                                const std::uint32_t ch = chains[idx - symoffset];
                                if ((ch | 1u) == (h1 | 1u)) {
                                    if (void* fn = detail::validateSymbolMatch(
                                            base, phdrs, phnum, symtab[idx], strtab, strsz,
                                            symbolName)) {
                                        return fn;
                                    }
                                }
                                if ((ch & 1u) != 0u) break;
                            }
                        }
                    }
                }
            }
        }
    }

    // 2. SysV hash table (`DT_HASH` — also present in Android libfmod.so).
    if (rawSysvHash != 0u) {
        const std::uintptr_t shAddr =
            detail::normalizeDynamicPtr(base, phdrs, phnum, rawSysvHash, 8u);
        if (shAddr != 0u) {
            const auto* hdr = reinterpret_cast<const std::uint32_t*>(shAddr);
            const std::uint32_t nbucket = hdr[0];
            const std::uint32_t nchain = hdr[1];
            if (nbucket > 0u && nbucket < (1u << 20) && nchain > 0u && nchain < (1u << 20)) {
                const std::size_t tableBytes =
                    (2u + static_cast<std::size_t>(nbucket) + static_cast<std::size_t>(nchain)) *
                    sizeof(std::uint32_t);
                if (detail::rangeInsideReadableLoad(base, phdrs, phnum, shAddr, tableBytes, false)) {
                    const auto* buckets = hdr + 2u;
                    const auto* chains = buckets + nbucket;
                    const std::uint32_t h = detail::sysvHash(symbolName);
                    std::uint32_t idx = buckets[h % nbucket];
                    for (std::uint32_t steps = 0;
                         idx != STN_UNDEF && idx < nchain && steps < nchain;
                         ++steps, idx = chains[idx]) {
                        const auto symAddr = reinterpret_cast<std::uintptr_t>(symtab + idx);
                        if (!detail::rangeInsideReadableLoad(
                                base, phdrs, phnum, symAddr, sizeof(ElfW(Sym)), false)) {
                            break;
                        }
                        if (void* fn = detail::validateSymbolMatch(
                                base, phdrs, phnum, symtab[idx], strtab, strsz, symbolName)) {
                            return fn;
                        }
                    }
                }
            }
        }
    }

    return nullptr;
}

// Takes a linker reference on the already-mapped module (never loads it for the
// first time) and returns the handle, or nullptr. Holding the handle keeps the
// mapping alive while SPZR's detours live inside it; callers must `dlclose()` it on
// uninstall. Returns nullptr when only the ELF fallback can see the module, which is
// fine: in that case the game itself owns the only reference.
inline void* retainModule(std::string_view moduleName = "libfmod.so") noexcept {
    if (moduleName.empty()) return nullptr;
    const std::string owned(moduleName);
    if (void* h = dlopen(owned.c_str(), RTLD_NOW | RTLD_NOLOAD)) return h;

    struct Ctx {
        std::string_view want;
        std::string path;
    } ctx{moduleName, {}};
    dl_iterate_phdr(
        [](dl_phdr_info* info, std::size_t, void* raw) -> int {
            auto* c = static_cast<Ctx*>(raw);
            if (info == nullptr || info->dlpi_name == nullptr) return 0;
            if (!pathEndsWithModule(info->dlpi_name, c->want)) return 0;
            c->path.assign(info->dlpi_name);
            return 1;
        },
        &ctx);
    if (!ctx.path.empty() && ctx.path != owned) {
        return dlopen(ctx.path.c_str(), RTLD_NOW | RTLD_NOLOAD);
    }
    return nullptr;
}

inline bool isModuleLoaded(std::string_view moduleName = "libfmod.so") noexcept {
    if (moduleName.empty()) return false;
    const std::string owned(moduleName);
    if (void* h = dlopen(owned.c_str(), RTLD_NOW | RTLD_NOLOAD)) {
        dlclose(h);
        return true;
    }

    struct Ctx {
        std::string_view want;
        bool found{false};
    } ctx{moduleName, false};

    dl_iterate_phdr(
        [](dl_phdr_info* info, std::size_t, void* raw) -> int {
            auto* c = static_cast<Ctx*>(raw);
            if (info == nullptr || info->dlpi_name == nullptr || info->dlpi_phdr == nullptr) {
                return 0;
            }
            if (!pathEndsWithModule(info->dlpi_name, c->want)) return 0;
            bool hasExec = false;
            bool hasDyn = false;
            for (int i = 0; i < info->dlpi_phnum; ++i) {
                const ElfW(Phdr)& ph = info->dlpi_phdr[i];
                if (ph.p_type == PT_LOAD && (ph.p_flags & (PF_R | PF_X)) == (PF_R | PF_X) &&
                    ph.p_filesz > 0u) {
                    hasExec = true;
                } else if (ph.p_type == PT_DYNAMIC && ph.p_filesz >= sizeof(ElfW(Dyn))) {
                    hasDyn = true;
                }
            }
            if (hasExec && hasDyn) {
                c->found = true;
                return 1;
            }
            return 0;
        },
        &ctx);
    return ctx.found;
}

enum class LookupPath : std::uint8_t {
    None = 0,
    SonameDlsym = 1,
    FullPathDlsym = 2,
    ElfDynamic = 3,
};

inline void* resolveModuleSymbol(const char* symbolName,
                                 std::string_view moduleName = "libfmod.so",
                                 LookupPath* pathOut = nullptr) noexcept {
    if (pathOut) *pathOut = LookupPath::None;
    if (symbolName == nullptr || symbolName[0] == '\0' || moduleName.empty()) return nullptr;

    // 1. Standard linker lookup by SONAME.
    const std::string soname(moduleName);
    if (void* h = dlopen(soname.c_str(), RTLD_NOW | RTLD_NOLOAD)) {
        void* sym = dlsym(h, symbolName);
        dlclose(h);
        if (sym != nullptr) {
            if (pathOut) *pathOut = LookupPath::SonameDlsym;
            return sym;
        }
    }

    // 2. Locate mapped module via `dl_iterate_phdr`: collect full path and fallback
    //    ELF dynamic address inside the callback, then try full-path `dlopen` outside
    //    `dl_iterate_phdr` (so we never re-enter Bionic's loader lock).
    struct Ctx {
        std::string_view want;
        const char* sym;
        std::string fullPath;
        void* elfAddr{nullptr};
    } ctx{moduleName, symbolName, {}, nullptr};

    dl_iterate_phdr(
        [](dl_phdr_info* info, std::size_t, void* raw) -> int {
            auto* c = static_cast<Ctx*>(raw);
            if (info == nullptr || info->dlpi_name == nullptr || info->dlpi_phdr == nullptr) {
                return 0;
            }
            if (!pathEndsWithModule(info->dlpi_name, c->want)) return 0;
            if (c->fullPath.empty() && info->dlpi_name[0] != '\0') {
                c->fullPath.assign(info->dlpi_name);
            }
            c->elfAddr = resolveElfDynamicSymbol(
                static_cast<std::uintptr_t>(info->dlpi_addr), info->dlpi_phdr, info->dlpi_phnum,
                c->sym);
            return c->elfAddr != nullptr ? 1 : 0;
        },
        &ctx);

    if (!ctx.fullPath.empty() && ctx.fullPath != soname) {
        if (void* h = dlopen(ctx.fullPath.c_str(), RTLD_NOW | RTLD_NOLOAD)) {
            void* sym = dlsym(h, symbolName);
            dlclose(h);
            if (sym != nullptr) {
                if (pathOut) *pathOut = LookupPath::FullPathDlsym;
                return sym;
            }
        }
    }

    if (ctx.elfAddr != nullptr) {
        if (pathOut) *pathOut = LookupPath::ElfDynamic;
        return ctx.elfAddr;
    }
    return nullptr;
}

#else

inline bool isModuleLoaded(std::string_view = "libfmod.so") noexcept { return false; }
inline void* retainModule(std::string_view = "libfmod.so") noexcept { return nullptr; }
inline void* resolveModuleSymbol(const char*, std::string_view = "libfmod.so") noexcept {
    return nullptr;
}

#endif

} // namespace spzr::audio::fmod_lookup
