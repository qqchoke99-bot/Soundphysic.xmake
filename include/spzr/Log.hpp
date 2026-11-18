#pragma once

// One logging surface, two sinks.
//
//  * logcat via the preloader logger (tag "Sound Physic Zero Remastered")
//  * a diagnostic file next to the mod, <modRoot>/spzr-log.txt, so a report can be
//    read on the device without a cable and without a logcat filter dropping lines.
//
// Both sinks exist because they fail differently: logcat is lost to ring-buffer
// rotation and filters, the file is lost if the mod never learns its directory.
//
// Messages use fmt syntax ("{}"), never printf conversions ("%p"). The preloader
// logger is fmt-based and would print "%p" literally while silently dropping the
// argument, which is exactly how every pointer in an earlier crash log became the
// text "%p". The static_assert below makes that unbuildable.

#include <cstdarg>
#include <cstddef>
#include <string_view>

#if defined(SPZR_HOST_TEST)
#include <cstdio>
#include <fmt/format.h> // same formatter as the preloader logger

// Formatting goes through fmt even on the host, so a message that would not compile
// on device cannot silently turn into a printf call here.
#define SPZR_LOG_EMIT(level, console, ...)                                            \
    do {                                                                              \
        const std::string spzrLine = ::fmt::format(__VA_ARGS__);                      \
        std::fprintf(stderr, "[SPZR][%s] %s\n", level, spzrLine.c_str());             \
    } while (0)
#else
#include <pl/Logger.hpp>
#include "spzr/DiagLog.hpp"
#endif

namespace spzr::log {
// True when the format string contains a printf-style conversion.
constexpr bool hasPrintfConversion(std::string_view format) {
    for (std::size_t i = 0; i + 1 < format.size(); ++i) {
        if (format[i] != '%') continue;
        const char next = format[i + 1];
        if (next == '%') {
            ++i;
            continue;
        }
        if (next == 'p' || next == 'd' || next == 'i' || next == 'u' || next == 'x' ||
            next == 'X' || next == 's' || next == 'f' || next == 'g' || next == 'l' ||
            next == 'z')
            return true;
    }
    return false;
}
} // namespace spzr::log

#define SPZR_LOG_FIRST_ARG(first, ...) first
#define SPZR_LOG_FORMAT_CHECK(fmt)                                                     \
    static_assert(!::spzr::log::hasPrintfConversion(fmt),                              \
                  "SPZR log messages must use fmt syntax ({}), not printf conversions")

#if defined(SPZR_HOST_TEST)
#define SPZR_LOGI(...)                                                                 \
    do { SPZR_LOG_FORMAT_CHECK(SPZR_LOG_FIRST_ARG(__VA_ARGS__));                       \
         SPZR_LOG_EMIT("I", 1, __VA_ARGS__); } while (0)
#define SPZR_LOGW(...)                                                                 \
    do { SPZR_LOG_FORMAT_CHECK(SPZR_LOG_FIRST_ARG(__VA_ARGS__));                       \
         SPZR_LOG_EMIT("W", 1, __VA_ARGS__); } while (0)
#define SPZR_LOGE(...)                                                                 \
    do { SPZR_LOG_FORMAT_CHECK(SPZR_LOG_FIRST_ARG(__VA_ARGS__));                       \
         SPZR_LOG_EMIT("E", 1, __VA_ARGS__); } while (0)
#else
namespace spzr::log {
inline ::pl::log::Logger& engineLogger() {
#if defined(SPZR_NEWER_SUPPORT)
    return ::pl::log::Logger::getOrCreate("SPZR Newer Support");
#else
    return ::pl::log::Logger::getOrCreate("Sound Physic Zero Remastered");
#endif
}
} // namespace spzr::log

// Formats once, then feeds both sinks. fmt::format gives us the same semantics as
// the preloader logger, so the two cannot drift apart.
#define SPZR_LOG_EMIT(level_token, level_char, ...)                                    \
    do {                                                                               \
        try {                                                                          \
            const std::string spzrLine = ::fmt::format(__VA_ARGS__);                  \
            ::spzr::diag::logPrint(level_char, spzrLine.c_str());                     \
            ::spzr::log::engineLogger().level_token("{}", spzrLine);                  \
        } catch (...) {                                                                \
            /* Logging must never take the mod down. */                                \
        }                                                                              \
    } while (0)

#define SPZR_LOGI(...)                                                                 \
    do { SPZR_LOG_FORMAT_CHECK(SPZR_LOG_FIRST_ARG(__VA_ARGS__));                       \
         SPZR_LOG_EMIT(info, "I", __VA_ARGS__); } while (0)
#define SPZR_LOGW(...)                                                                 \
    do { SPZR_LOG_FORMAT_CHECK(SPZR_LOG_FIRST_ARG(__VA_ARGS__));                       \
         SPZR_LOG_EMIT(warn, "W", __VA_ARGS__); } while (0)
#define SPZR_LOGE(...)                                                                 \
    do { SPZR_LOG_FORMAT_CHECK(SPZR_LOG_FIRST_ARG(__VA_ARGS__));                       \
         SPZR_LOG_EMIT(error, "E", __VA_ARGS__); } while (0)
#endif

// Raw line, no formatting: for text that may contain braces.
#define SPZR_LOG_RAW(level_char, text) ::spzr::diag::logPrint(level_char, text)
