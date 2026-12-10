#include "xplayer_util.h"

#include "xplayer_ctx.h"
#include "xplayer_log.h"
#include "xqc_video_ctx.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#define XQC_FMT_K 1000

xqc_usec_t
xplayer_now_usec(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return (xqc_usec_t)now.tv_sec * 1000000u
           + (xqc_usec_t)now.tv_nsec / 1000u;
}

xqc_usec_t
xplayer_xquic_now_usec(void)
{
    /*
     * Keep packet ingress in the same realtime domain as xquic's default
     * xqc_now implementation.  xqc_engine_callback_t timestamp callbacks are
     * process-global in the bundled library, so installing the player's
     * CLOCK_MONOTONIC helper there would also change unrelated engines.
     */
    struct timeval now;
    if (gettimeofday(&now, NULL) != 0) {
        return 0;
    }
    return (xqc_usec_t)now.tv_sec * 1000000u + (xqc_usec_t)now.tv_usec;
}

double
clamp(double x, double lo, double hi)
{
    return x < lo ? lo : (x > hi ? hi : x);
}

double
clamp01(double x)
{
    return clamp(x, 0.0, 1.0);
}

double
xqc_pos(double x)
{
    return x > 0.0 ? x : 0.0;
}

double
sigmoid(double x)
{
    if (x > 50.0) return 1.0;
    if (x < -50.0) return 0.0;
    return 1.0 / (1.0 + exp(-x));
}

int
xqc_max(int x, int y)
{
    return x > y ? x : y;
}

int
xqc_min(int x, int y)
{
    return x < y ? x : y;
}

int
xqc_player_download_video_count(const xqc_player_ctx_t *player)
{
    int count = player ? player->config.download_video_count : VIDEO_SIZE;
    if (count <= 0) count = VIDEO_SIZE;
    if (count > VIDEO_SIZE) count = VIDEO_SIZE;
    return count;
}

int
xqc_video_is_current(xqc_player_ctx_t *player, int video_index)
{
    if (!player) return 0;

    for (int i = 0; i < video_index; i++) {
        xqc_video_ctx_t *vc = player->videos[i];
        xqc_video_state_t vc_state =
            atomic_load_explicit(&vc->state, memory_order_acquire);

        if (vc_state == XQC_VIDEO_PAUSING
            || vc_state == XQC_VIDEO_TRANSMITTING)
        {
            return 0;
        }
    }

    return 1;
}

int
xqc_replace_path(char *url_buf, size_t buf_size, const char *new_filename)
{
    if (url_buf == NULL || new_filename == NULL) {
        LOGE("Path", "Error: null argument in xqc_replace_path");
        return -1;
    }

    char   *slash      = strrchr(url_buf, '/');
    size_t  prefix_len = 0;

    if (slash != NULL) {
        prefix_len = (size_t)(slash - url_buf) + 1;
    }

    size_t name_len = strlen(new_filename);
    if (prefix_len + name_len + 1 > buf_size) {
        LOGE("Path", "Error: buffer too small (%zu < %zu)",
             buf_size, prefix_len + name_len + 1);
        return -1;
    }

    url_buf[prefix_len] = '\0';
    memcpy(url_buf + prefix_len, new_filename, name_len + 1);

    return 0;
}

void
xqc_fmt_time_ms(double seconds, char *buf, size_t n)
{
    int m = (int)(seconds / 60.0);
    double s = seconds - m * 60.0;
    snprintf(buf, n, "%02d:%06.3f", m, s);
}

void
xqc_fmt_bytes(unsigned long bytes, char *buf, size_t n)
{
    const char *unit = "B";
    double v = (double)bytes;

    if (v >= XQC_FMT_K) {
        v /= XQC_FMT_K;
        unit = "KB";
    }
    if (v >= XQC_FMT_K) {
        v /= XQC_FMT_K;
        unit = "MB";
    }
    if (v >= XQC_FMT_K) {
        v /= XQC_FMT_K;
        unit = "GB";
    }

    snprintf(buf, n, "%.3f%s", v, unit);
}
