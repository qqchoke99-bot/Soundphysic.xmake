// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "spzr/DiagLog.hpp"

#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#if !defined(SPZR_HOST_TEST)
#include <android/log.h>
#endif

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace spzr::diag {
namespace {

constexpr std::size_t kBufferLines = 512;
constexpr std::size_t kFlushIntervalMs = 1500;
constexpr const char* kFileName = "spzr-log.txt";
constexpr const char* kPrevFileName = "spzr-log.prev.txt";

std::mutex g_mutex;
std::string g_directory;
FILE* g_file = nullptr;
std::vector<std::string> g_buffer;
// The first few lines after a session opens are flushed immediately: if the process
// dies hard during startup, the beginning of the story is already on disk.
constexpr int kEarlyFlushLines = 8;
int g_earlyFlushRemaining = 0;
std::uint64_t g_lastFlushMs = 0;

#if defined(SPZR_HOST_TEST)
constexpr const char* kLogcatTag = nullptr; // host: file sink only
#elif defined(SPZR_NEWER_SUPPORT)
constexpr const char* kLogcatTag = "SPZR Newer Support";
#else
constexpr const char* kLogcatTag = "Sound Physic Zero Remastered";
#endif

// Mirrors one already-formatted line straight to logcat.
//
// This exists because `logPrint()` is also called DIRECTLY (state dumps, raw lines)
// and by the mod's own `spzr::diag::logPrint` path, neither of which necessarily goes
// through the preloader logger. Device reports showed a complete `spzr-log.txt` with
// nothing at all in logcat, which makes "run it and send me logcat" impossible.
// `__android_log_print` is liblog, already linked and already used by pl::log::Logger,
// so this adds no new dependency.
void mirrorToLogcat(const char* level, const char* message) noexcept {
#if defined(SPZR_HOST_TEST)
    (void)level;
    (void)message;
    return;
#else
    if (kLogcatTag == nullptr) return;
    const char* text = (message != nullptr) ? message : "";
    const char tag = (level != nullptr && level[0] != '\0') ? level[0] : 'I';
    int priority = ANDROID_LOG_INFO;
    switch (tag) {
        case 'W': priority = ANDROID_LOG_WARN; break;
        case 'E': priority = ANDROID_LOG_ERROR; break;
        case 'D': priority = ANDROID_LOG_DEBUG; break;
        default: priority = ANDROID_LOG_INFO; break;
    }
    // liblog truncates around 4 KiB per call; SPZR lines are far shorter, but a
    // diagnostic dump line could in principle grow, so cap defensively.
    constexpr std::size_t kMaxLine = 3500;
    std::size_t length = std::strlen(text);
    if (length > kMaxLine) length = kMaxLine;
    __android_log_print(priority, kLogcatTag, "%.*s", static_cast<int>(length), text);
#endif
}

std::uint64_t nowMs() noexcept {
    timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000ULL +
           static_cast<std::uint64_t>(ts.tv_nsec) / 1'000'000ULL;
}

std::string timestamp() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    tm parts{};
    localtime_r(&ts.tv_sec, &parts);
    char clock[32]{};
    const std::size_t n = std::strftime(clock, sizeof(clock), "%H:%M:%S", &parts);
    char withMillis[48]{};
    std::snprintf(withMillis, sizeof(withMillis), "%.*s.%03ld", static_cast<int>(n), clock,
                  ts.tv_nsec / 1'000'000L);
    return withMillis;
}

std::string pathInDirectory(const char* name) {
    std::string path = g_directory;
    if (!path.empty() && path.back() != '/') path += '/';
    path += name;
    return path;
}

// Writes the buffered lines. Caller holds g_mutex.
void flushLocked() {
    if (g_file == nullptr || g_buffer.empty()) return;
    for (const std::string& line : g_buffer) {
        std::fwrite(line.data(), 1, line.size(), g_file);
        std::fputc('\n', g_file);
    }
    g_buffer.clear();
    std::fflush(g_file);
    g_lastFlushMs = nowMs();
}

} // namespace

void setDirectory(std::string modRootDir) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_directory = std::move(modRootDir);
}

bool fileEnabled() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_file != nullptr;
}

void openSession(const char* version, const char* targetMinecraft) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_directory.empty()) return;

    const std::string path = pathInDirectory(kFileName);
    // Keep the previous run for comparison, then start fresh so what is read is
    // always the current session.
    std::rename(path.c_str(), pathInDirectory(kPrevFileName).c_str());

    g_file = std::fopen(path.c_str(), "a");
    if (g_file == nullptr) return; // file sink disabled; the console sink continues
    g_buffer.clear();
    g_earlyFlushRemaining = kEarlyFlushLines;

    utsname os{};
    const bool haveUname = uname(&os) == 0;
    const long pageSize = sysconf(_SC_PAGESIZE);
    char header[640]{};
    std::snprintf(header, sizeof(header),
                  "==========================================================\n"
                  " Sound Physic Zero Remastered %s - automatic diagnostic log\n"
                  " target Minecraft %s | pid %d | page size %ld\n"
                  " device %s %s %s\n"
                  "==========================================================\n",
                  version != nullptr ? version : "?",
                  targetMinecraft != nullptr ? targetMinecraft : "?",
                  static_cast<int>(getpid()), pageSize,
                  haveUname ? os.sysname : "?", haveUname ? os.release : "?",
                  haveUname ? os.machine : "?");
    std::fwrite(header, 1, std::strlen(header), g_file);
    std::fflush(g_file);
    g_lastFlushMs = nowMs();
}

void shutdown() {
    std::lock_guard<std::mutex> lock(g_mutex);
    flushLocked();
    if (g_file != nullptr) {
        std::fclose(g_file);
        g_file = nullptr;
    }
    g_buffer.clear();
}

void logPrint(const char* level, const char* message) {
    // Always mirror first: logcat must never depend on the file sink being open
    // (a read-only mod directory would otherwise silence logcat too).
    mirrorToLogcat(level, message);

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file == nullptr) return;

    std::string line = timestamp();
    line += ' ';
    line += (level != nullptr) ? level : "I";
    line += ' ';
    line += (message != nullptr) ? message : "";
    if (g_buffer.size() < kBufferLines) g_buffer.push_back(std::move(line));

    if (g_earlyFlushRemaining > 0) {
        --g_earlyFlushRemaining;
        flushLocked();
    }
}

void flushIfDue() noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file == nullptr || g_buffer.empty()) return;
    if (nowMs() - g_lastFlushMs < kFlushIntervalMs) return;
    flushLocked();
}

} // namespace spzr::diag
