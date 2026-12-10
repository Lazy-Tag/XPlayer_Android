#ifndef XPLAYER_LOG_H
#define XPLAYER_LOG_H

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ANDROID__)
#include <android/log.h>
#endif

/* ===== ANSI colors ===== */
#define COLOR_RESET    "\033[0m"
#define COLOR_DEBUG    "\033[36m"
#define COLOR_INFO     "\033[32m"
#define COLOR_WARN     "\033[33m"
#define COLOR_ERROR    "\033[31m"
#define COLOR_CONSUMER "\033[94m"

/* ===== Levels ===== */
#define LOG_LEVEL_DEBUG 0
#define LOG_LEVEL_INFO  1
#define LOG_LEVEL_WARN  2
#define LOG_LEVEL_ERROR 3

#ifndef LOG_LEVEL
#define LOG_LEVEL LOG_LEVEL_INFO
#endif

void xqc_log_set_start_now(void);
uint64_t xqc_log_elapsed_msec(void);
void xqc_log_timestamp(char *buf, size_t len);

static inline void
xqc_logf(const char *color, const char *level,
         const char *module, const char *fmt, ...)
{
  const char *level_name = level ? level : "";
  const char *module_name = module ? module : "";
#if !defined(__ANDROID__)
  const char *hdr_color = color;
  if (strcmp(module_name, "Consumer") == 0) {
    if (strcmp(level_name, "WARN") != 0 && strcmp(level_name, "ERROR") != 0) {
      hdr_color = COLOR_CONSUMER;
    }
  }
#endif

  char ts[16];
  xqc_log_timestamp(ts, sizeof(ts));
#if defined(__ANDROID__)
  (void)color;
  int priority = ANDROID_LOG_INFO;
  if (strcmp(level_name, "DEBUG") == 0) {
    priority = ANDROID_LOG_DEBUG;
  } else if (strcmp(level_name, "WARN") == 0) {
    priority = ANDROID_LOG_WARN;
  } else if (strcmp(level_name, "ERROR") == 0) {
    priority = ANDROID_LOG_ERROR;
  }

  char prefix[96];
  int prefix_result = snprintf(prefix, sizeof(prefix), "[%s %s %s] ",
                               ts, level_name, module_name);
  size_t prefix_len = prefix_result > 0 ? (size_t)prefix_result : 0;
  if (prefix_len >= sizeof(prefix)) prefix_len = sizeof(prefix) - 1;
  size_t fmt_len = fmt ? strlen(fmt) : 0;
  char inline_format[512];
  char *android_format = inline_format;
  size_t required = prefix_len + fmt_len + 1;
  if (required > sizeof(inline_format)) {
    android_format = (char *)malloc(required);
  }
  if (android_format) {
    memcpy(android_format, prefix, prefix_len);
    if (fmt_len > 0) memcpy(android_format + prefix_len, fmt, fmt_len);
    android_format[prefix_len + fmt_len] = '\0';
  }

  va_list ap;
  va_start(ap, fmt);
  __android_log_vprint(priority, "XPlayerNative",
                       android_format ? android_format : (fmt ? fmt : ""), ap);
  va_end(ap);
  if (android_format != inline_format) free(android_format);
#else
  fprintf(stdout, "%s[%s %s %s]%s ",
          hdr_color, ts, level_name, module_name, COLOR_RESET);

  va_list ap;
  va_start(ap, fmt);
  vfprintf(stdout, fmt, ap);
  va_end(ap);

  fputc('\n', stdout);
#endif
}

#define LOGD(module, fmt, ...) \
  do { if (LOG_LEVEL <= LOG_LEVEL_DEBUG) \
    xqc_logf(COLOR_DEBUG, "DEBUG", module, fmt, ##__VA_ARGS__); } while (0)

#define LOGI(module, fmt, ...) \
  do { if (LOG_LEVEL <= LOG_LEVEL_INFO) \
    xqc_logf(COLOR_INFO, "INFO", module, fmt, ##__VA_ARGS__); } while (0)

#define LOGW(module, fmt, ...) \
  do { if (LOG_LEVEL <= LOG_LEVEL_WARN) \
    xqc_logf(COLOR_WARN, "WARN", module, fmt, ##__VA_ARGS__); } while (0)

#define LOGE(module, fmt, ...) \
  do { if (LOG_LEVEL <= LOG_LEVEL_ERROR) \
    xqc_logf(COLOR_ERROR, "ERROR", module, fmt, ##__VA_ARGS__); } while (0)

#endif /* XPLAYER_LOG_H */
