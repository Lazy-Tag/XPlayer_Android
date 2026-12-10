#ifndef XPLAYER_BRIDGE_LOG_H
#define XPLAYER_BRIDGE_LOG_H

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>

#include "xplayer_bridge_api.h"

#if !defined(XPLAYER_BRIDGE_LOG_TAG)
#define XPLAYER_BRIDGE_LOG_TAG "XPlayerBridge"
#endif

typedef enum xplayer_bridge_log_level_e {
    XPLAYER_BRIDGE_LOG_DEBUG = 0,
    XPLAYER_BRIDGE_LOG_INFO = 1,
    XPLAYER_BRIDGE_LOG_WARN = 2,
    XPLAYER_BRIDGE_LOG_ERROR = 3,
} xplayer_bridge_log_level_t;

#if !defined(XPLAYER_BRIDGE_LOG_DISABLE)
#if defined(__ANDROID__)
#include <android/log.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
static inline void
xplayer_bridge_log_write(xplayer_bridge_log_level_t level,
                         const char *format, ...)
    __attribute__((format(printf, 2, 3)));
#endif

static inline void
xplayer_bridge_log_write(xplayer_bridge_log_level_t level,
                         const char *format, ...)
{
    va_list arguments;

    if (format == NULL) {
        return;
    }
    va_start(arguments, format);
#if defined(__ANDROID__)
    int priority = ANDROID_LOG_DEBUG;
    switch (level) {
    case XPLAYER_BRIDGE_LOG_INFO:
        priority = ANDROID_LOG_INFO;
        break;
    case XPLAYER_BRIDGE_LOG_WARN:
        priority = ANDROID_LOG_WARN;
        break;
    case XPLAYER_BRIDGE_LOG_ERROR:
        priority = ANDROID_LOG_ERROR;
        break;
    case XPLAYER_BRIDGE_LOG_DEBUG:
    default:
        break;
    }
    (void)__android_log_vprint(priority, XPLAYER_BRIDGE_LOG_TAG, format,
                              arguments);
#else
    const char *label = "D";
    switch (level) {
    case XPLAYER_BRIDGE_LOG_INFO:
        label = "I";
        break;
    case XPLAYER_BRIDGE_LOG_WARN:
        label = "W";
        break;
    case XPLAYER_BRIDGE_LOG_ERROR:
        label = "E";
        break;
    case XPLAYER_BRIDGE_LOG_DEBUG:
    default:
        break;
    }
    (void)fprintf(stderr, "[%s][%s] ", XPLAYER_BRIDGE_LOG_TAG, label);
    (void)vfprintf(stderr, format, arguments);
    (void)fputc('\n', stderr);
#endif
    va_end(arguments);
}

#define XPLAYER_BRIDGE_LOGD(...) \
    xplayer_bridge_log_write(XPLAYER_BRIDGE_LOG_DEBUG, __VA_ARGS__)
#define XPLAYER_BRIDGE_LOGI(...) \
    xplayer_bridge_log_write(XPLAYER_BRIDGE_LOG_INFO, __VA_ARGS__)
#define XPLAYER_BRIDGE_LOGW(...) \
    xplayer_bridge_log_write(XPLAYER_BRIDGE_LOG_WARN, __VA_ARGS__)
#define XPLAYER_BRIDGE_LOGE(...) \
    xplayer_bridge_log_write(XPLAYER_BRIDGE_LOG_ERROR, __VA_ARGS__)
#else
#define XPLAYER_BRIDGE_LOGD(...) ((void)0)
#define XPLAYER_BRIDGE_LOGI(...) ((void)0)
#define XPLAYER_BRIDGE_LOGW(...) ((void)0)
#define XPLAYER_BRIDGE_LOGE(...) ((void)0)
#endif

static inline const char *
xplayer_bridge_result_label(int result)
{
    switch (result) {
    case XPLAYER_BRIDGE_OK:
        return "OK";
    case XPLAYER_BRIDGE_EOF:
        return "EOF";
    case XPLAYER_BRIDGE_INVALID_ARGUMENT:
        return "INVALID_ARGUMENT";
    case XPLAYER_BRIDGE_NOT_FOUND:
        return "NOT_FOUND";
    case XPLAYER_BRIDGE_CLOSED:
        return "CLOSED";
    case XPLAYER_BRIDGE_IO_ERROR:
        return "IO_ERROR";
    case XPLAYER_BRIDGE_INVALID_STATE:
        return "INVALID_STATE";
    case XPLAYER_BRIDGE_NO_MEMORY:
        return "NO_MEMORY";
    case XPLAYER_BRIDGE_CORE_UNAVAILABLE:
        return "CORE_UNAVAILABLE";
    case XPLAYER_BRIDGE_CANCELLED:
        return "CANCELLED";
    case XPLAYER_BRIDGE_ABI_MISMATCH:
        return "ABI_MISMATCH";
    default:
        return "UNKNOWN";
    }
}

#endif /* XPLAYER_BRIDGE_LOG_H */
