#pragma once

// One logging surface, two sinks.
//
//  * logcat via the preloader logger (tag "Sound Physic Zero Remastered")
//  * a diagnostic file next to the mod, <modRoot>/sprz-log.txt, so a report can be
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

#if defined(SPRZ_HOST_TEST)
#include <cstdio>
#include <fmt/format.h> // same formatter as the preloader logger

// Formatting goes through fmt even on the host, so a message that would not compile
// on device cannot silently turn into a printf call here.
#define SPRZ_LOG_EMIT(level, console, ...)                                            \
    do {                                                                              \
        const std::string sprintzLine = ::fmt::format(__VA_ARGS__);                    \
        std::fprintf(stderr, "[SPRZ][%s] %s\n", level, sprintzLine.c_str());           \
    } while (0)
#else
#include <pl/Logger.hpp>
#include "sprz/DiagLog.hpp"
#endif

namespace sprz::log {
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
} // namespace sprz::log

#define SPRZ_LOG_FIRST_ARG(first, ...) first
#define SPRZ_LOG_FORMAT_CHECK(fmt)                                                     \
    static_assert(!::sprz::log::hasPrintfConversion(fmt),                              \
                  "SPRZ log messages must use fmt syntax ({}), not printf conversions")

#if defined(SPRZ_HOST_TEST)
#define SPRZ_LOGI(...)                                                                 \
    do { SPRZ_LOG_FORMAT_CHECK(SPRZ_LOG_FIRST_ARG(__VA_ARGS__));                       \
         SPRZ_LOG_EMIT("I", 1, __VA_ARGS__); } while (0)
#define SPRZ_LOGW(...)                                                                 \
    do { SPRZ_LOG_FORMAT_CHECK(SPRZ_LOG_FIRST_ARG(__VA_ARGS__));                       \
         SPRZ_LOG_EMIT("W", 1, __VA_ARGS__); } while (0)
#define SPRZ_LOGE(...)                                                                 \
    do { SPRZ_LOG_FORMAT_CHECK(SPRZ_LOG_FIRST_ARG(__VA_ARGS__));                       \
         SPRZ_LOG_EMIT("E", 1, __VA_ARGS__); } while (0)
#else
namespace sprz::log {
inline ::pl::log::Logger& engineLogger() {
    return ::pl::log::Logger::getOrCreate("Sound Physic Zero Remastered");
}
} // namespace sprz::log

// Formats once, then feeds both sinks. fmt::format gives us the same semantics as
// the preloader logger, so the two cannot drift apart.
#define SPRZ_LOG_EMIT(level_token, level_char, ...)                                    \
    do {                                                                               \
        try {                                                                          \
            const std::string sprintzLine = ::fmt::format(__VA_ARGS__);                \
            ::sprz::diag::logPrint(level_char, sprintzLine.c_str());                   \
            ::sprz::log::engineLogger().level_token("{}", sprintzLine);                \
        } catch (...) {                                                                \
            /* Logging must never take the mod down. */                                \
        }                                                                              \
    } while (0)

#define SPRZ_LOGI(...)                                                                 \
    do { SPRZ_LOG_FORMAT_CHECK(SPRZ_LOG_FIRST_ARG(__VA_ARGS__));                       \
         SPRZ_LOG_EMIT(info, "I", __VA_ARGS__); } while (0)
#define SPRZ_LOGW(...)                                                                 \
    do { SPRZ_LOG_FORMAT_CHECK(SPRZ_LOG_FIRST_ARG(__VA_ARGS__));                       \
         SPRZ_LOG_EMIT(warn, "W", __VA_ARGS__); } while (0)
#define SPRZ_LOGE(...)                                                                 \
    do { SPRZ_LOG_FORMAT_CHECK(SPRZ_LOG_FIRST_ARG(__VA_ARGS__));                       \
         SPRZ_LOG_EMIT(error, "E", __VA_ARGS__); } while (0)
#endif

// Raw line, no formatting: for text that may contain braces.
#define SPRZ_LOG_RAW(level_char, text) ::sprz::diag::logPrint(level_char, text)
