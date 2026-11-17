#pragma once

// Fault-safe, seccomp-safe in-process memory read helper.
//
// Why NOT process_vm_readv():
//   Android 14+ untrusted_app seccomp-BPF blocks __NR_process_vm_readv (270 on
//   arm64) and terminates the caller immediately with fatal SIGSYS (SYS_SECCOMP)
//   on the very first call.
//
// Why a thread-local nonblocking pipe:
//   pipe2(), write(), read(), and close() are core POSIX/Bionic syscalls allowed
//   unconditionally in every Android app sandbox. When write(pipe_w, remote, n)
//   runs, the kernel validates and copies [remote, remote + n) through
//   copy_from_user() with full page-table and exception-table handling:
//     * valid mapped pages (including Android 14 Scudo TBI-tagged 0xb4... heap
//       pointers under PR_TAGGED_ADDR_ENABLE) copy cleanly in one call;
//     * unmapped, freed, guard, or PROT_NONE pages return -1 with errno == EFAULT
//       and NEVER raise SIGSEGV, SIGBUS, or SIGSYS.
//   Pipe buffers hold at least one page (4096 B) and reads here are bounded to
//   <= 256 B, so writes are atomic under PIPE_BUF and never block.

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include <fcntl.h>
#include <unistd.h>

namespace spzr::mem {

constexpr std::size_t kMaxSafeReadBytes = 256;

// Strips AArch64 Top-Byte-Ignore (TBI / MTE / HWASan / Scudo) pointer tag bits
// when checking canonical user-space address range and alignment. The original
// tagged pointer is still passed to write() so MTE/TBI kernel rules are honored.
inline std::uintptr_t untagAddress(std::uintptr_t raw) noexcept {
#if defined(__aarch64__)
    return raw & 0x00FFFFFFFFFFFFFFULL;
#else
    return raw;
#endif
}

inline std::uintptr_t untagPointer(const void* ptr) noexcept {
    return untagAddress(reinterpret_cast<std::uintptr_t>(ptr));
}

// Rejects null, zero-page guard region (< 64 KiB), misaligned addresses,
// wraparound, and kernel-half virtual addresses before entering the kernel.
inline bool plausibleUserRange(const void* ptr, std::size_t bytes,
                               std::size_t alignment = 1) noexcept {
    if (ptr == nullptr || bytes == 0 || bytes > kMaxSafeReadBytes) return false;
    const std::uintptr_t addr = untagPointer(ptr);
    if (addr < 0x10000ULL) return false;
    if (alignment > 1 && (addr & (alignment - 1U)) != 0U) return false;
#if INTPTR_MAX == INT64_MAX
    // Covers 39-bit, 47-bit, 48-bit, and 52-bit user VA layouts while rejecting
    // kernel addresses (bit 55 set after TBI strip) and -1 sentinel values.
    constexpr std::uintptr_t kMaxUserVa = 0x000FFFFFFFFFFFFFULL;
    if (addr > kMaxUserVa || bytes > (kMaxUserVa - addr)) return false;
#else
    if (bytes > (~std::uintptr_t{0} - addr)) return false;
#endif
    return true;
}

// Checks whether a function pointer read from a vtable or signature scan is a
// plausible user-space code address (non-null, in user VA range, and 4-byte
// instruction-aligned on AArch64).
inline bool plausibleCodePointer(const void* fn) noexcept {
#if defined(__aarch64__)
    constexpr std::size_t kCodeAlign = 4;
#else
    constexpr std::size_t kCodeAlign = 1;
#endif
    return plausibleUserRange(fn, 4, kCodeAlign);
}

namespace detail {

class ProbePipe {
public:
    ProbePipe() noexcept { openPipe(); }
    ~ProbePipe() noexcept { closePipe(); }

    ProbePipe(const ProbePipe&) = delete;
    ProbePipe& operator=(const ProbePipe&) = delete;

    bool copy(const void* remote, void* local, std::size_t bytes) noexcept {
        if (!ready() && !openPipe()) return false;

        ssize_t written = -1;
        do {
            written = ::write(fds_[1], remote, bytes);
        } while (written < 0 && errno == EINTR);

#if defined(__aarch64__)
        // Bionic Scudo tags heap pointers with fixed TBI top byte 0xb4 when
        // hardware MTE is inactive (MTE tags live in 0x01..0x0f). On standard
        // Android kernels PR_TAGGED_ADDR_ENABLE accepts 0xb4 directly above; if
        // a custom kernel lacks PR_TAGGED_ADDR_ENABLE, retry once with the 0xb4
        // software tag cleared so valid Scudo pointers succeed while unmapped
        // addresses still return EFAULT cleanly.
        if (written < 0 && errno == EFAULT) {
            const auto raw = reinterpret_cast<std::uintptr_t>(remote);
            if ((raw >> 56) == 0xB4ULL) {
                const auto* untagged = reinterpret_cast<const void*>(untagAddress(raw));
                do {
                    written = ::write(fds_[1], untagged, bytes);
                } while (written < 0 && errno == EINTR);
            }
        }
#endif

        if (written < 0) {
            if (errno != EFAULT && errno != EAGAIN && errno != EWOULDBLOCK) {
                resetPipe();
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                drainPipe();
            }
            return false;
        }

        const auto produced = static_cast<std::size_t>(written);
        if (produced != bytes) {
            // Partial copy across a faulting page boundary: drain whatever landed
            // in the pipe so subsequent probes always start from an empty buffer.
            drainExact(produced);
            return false;
        }

        auto* dst = static_cast<std::uint8_t*>(local);
        std::size_t remaining = bytes;
        while (remaining > 0) {
            const ssize_t got = ::read(fds_[0], dst, remaining);
            if (got < 0) {
                if (errno == EINTR) continue;
                resetPipe();
                return false;
            }
            if (got == 0) {
                resetPipe();
                return false;
            }
            dst += static_cast<std::size_t>(got);
            remaining -= static_cast<std::size_t>(got);
        }
        return true;
    }

private:
    int fds_[2]{-1, -1};

    bool ready() const noexcept { return fds_[0] >= 0 && fds_[1] >= 0; }

    bool openPipe() noexcept {
#if defined(__linux__) || defined(__ANDROID__)
        if (::pipe2(fds_, O_CLOEXEC | O_NONBLOCK) == 0) return true;
#else
        if (::pipe(fds_) == 0) {
            for (int fd : fds_) {
                const int fdFlags = ::fcntl(fd, F_GETFD);
                if (fdFlags >= 0) (void)::fcntl(fd, F_SETFD, fdFlags | FD_CLOEXEC);
                const int flFlags = ::fcntl(fd, F_GETFL);
                if (flFlags >= 0) (void)::fcntl(fd, F_SETFL, flFlags | O_NONBLOCK);
            }
            return true;
        }
#endif
        fds_[0] = -1;
        fds_[1] = -1;
        return false;
    }

    void closePipe() noexcept {
        if (fds_[0] >= 0) ::close(fds_[0]);
        if (fds_[1] >= 0) ::close(fds_[1]);
        fds_[0] = -1;
        fds_[1] = -1;
    }

    void resetPipe() noexcept {
        closePipe();
        (void)openPipe();
    }

    void drainExact(std::size_t count) noexcept {
        std::uint8_t scratch[kMaxSafeReadBytes];
        std::size_t remaining = count;
        while (remaining > 0) {
            const std::size_t chunk =
                remaining < sizeof(scratch) ? remaining : sizeof(scratch);
            const ssize_t got = ::read(fds_[0], scratch, chunk);
            if (got < 0) {
                if (errno == EINTR) continue;
                resetPipe();
                return;
            }
            if (got == 0) {
                resetPipe();
                return;
            }
            remaining -= static_cast<std::size_t>(got);
        }
    }

    void drainPipe() noexcept {
        std::uint8_t scratch[kMaxSafeReadBytes];
        for (int guard = 0; guard < 32; ++guard) {
            const ssize_t got = ::read(fds_[0], scratch, sizeof(scratch));
            if (got <= 0) {
                if (got < 0 && errno == EINTR) continue;
                return;
            }
        }
        resetPipe();
    }
};

} // namespace detail

inline bool safeRead(const void* remote, void* local, std::size_t bytes,
                     std::size_t alignment = 1) noexcept {
    if (local == nullptr || !plausibleUserRange(remote, bytes, alignment)) return false;
    thread_local detail::ProbePipe probe;
    return probe.copy(remote, local, bytes);
}

template <typename T>
inline bool safeReadValue(const void* remote, T& out) noexcept {
    static_assert(std::is_trivially_copyable_v<T>,
                  "safeReadValue requires a trivially copyable type");
    static_assert(sizeof(T) <= kMaxSafeReadBytes,
                  "safeReadValue exceeds maximum single-probe size");
    return safeRead(remote, &out, sizeof(T), alignof(T));
}

template <typename T>
inline bool safeReadField(const void* object, std::size_t byteOffset, T& out) noexcept {
    if (!plausibleUserRange(object, sizeof(void*), alignof(void*))) return false;
    const auto base = reinterpret_cast<std::uintptr_t>(object);
    if (byteOffset > (~std::uintptr_t{0} - base)) return false;
    return safeReadValue<T>(reinterpret_cast<const void*>(base + byteOffset), out);
}

} // namespace spzr::mem
