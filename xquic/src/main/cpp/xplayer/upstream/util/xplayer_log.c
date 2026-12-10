#include "xplayer_log.h"

#include "xplayer_util.h"

#include <stdatomic.h>
#include <stdio.h>
#include <sys/time.h>
#include <time.h>

static _Atomic uint64_t g_xqc_log_start_usec = 0;

void
xqc_log_set_start_now(void)
{
    atomic_store_explicit(&g_xqc_log_start_usec, (uint64_t)xplayer_now_usec(),
                          memory_order_release);
}

uint64_t
xqc_log_elapsed_msec(void)
{
    uint64_t start = atomic_load_explicit(&g_xqc_log_start_usec,
                                          memory_order_acquire);
    if (start == 0) {
        return 0;
    }

    uint64_t now = (uint64_t)xplayer_now_usec();
    if (now <= start) {
        return 0;
    }

    return (now - start) / 1000;
}

void
xqc_log_timestamp(char *buf, size_t len)
{
    if (!buf || len == 0) {
        return;
    }

    struct timeval tv;
    if (gettimeofday(&tv, NULL) != 0) {
        snprintf(buf, len, "00:00:000000");
        return;
    }

    struct tm tm_buf;
    localtime_r(&tv.tv_sec, &tm_buf);
    snprintf(buf, len, "%02d:%02d:%06ld",
             tm_buf.tm_min, tm_buf.tm_sec, (long)tv.tv_usec);
}
