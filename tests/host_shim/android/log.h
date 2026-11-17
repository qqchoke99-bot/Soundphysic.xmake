#pragma once
// Host stand-in for <android/log.h> used by OpenAL Soft's Android backend stubs.
#include <cstdio>
typedef enum android_LogPriority {
    ANDROID_LOG_UNKNOWN = 0, ANDROID_LOG_DEFAULT, ANDROID_LOG_VERBOSE, ANDROID_LOG_DEBUG,
    ANDROID_LOG_INFO, ANDROID_LOG_WARN, ANDROID_LOG_ERROR, ANDROID_LOG_FATAL, ANDROID_LOG_SILENT
} android_LogPriority;
inline int __android_log_print(int, const char*, const char*, ...) { return 0; }
inline int __android_log_write(int, const char*, const char*) { return 0; }
