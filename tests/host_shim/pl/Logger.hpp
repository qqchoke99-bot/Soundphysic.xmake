#pragma once
// Host stand-in for the preloader logger. Engine TUs compiled with SPRZ_HOST_TEST
// route through sprz/Log.hpp instead, so this only has to satisfy the few TUs
// that still include <pl/Logger.hpp> directly.
#include <cstdio>
#include <string_view>
namespace pl::log {
class Logger {
public:
    static Logger& getOrCreate(std::string_view) {
        static Logger instance;
        return instance;
    }
    template<class... Args> void info(const char* format, Args&&...) const { std::fprintf(stderr, "[test][I] %s\n", format); }
    template<class... Args> void warn(const char* format, Args&&...) const { std::fprintf(stderr, "[test][W] %s\n", format); }
    template<class... Args> void error(const char* format, Args&&...) const { std::fprintf(stderr, "[test][E] %s\n", format); }
};
} // namespace pl::log
