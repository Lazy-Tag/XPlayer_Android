#include "xplayer_idle_checker.h"

#include "xplayer_ctx.h"
#include "xplayer_log.h"
#include "xplayer_request.h"
#include "xplayer_util.h"

#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

void
xqc_player_idle_begin(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return;

    uint64_t expected = 0;
    uint64_t now = xplayer_now_usec();
    (void)atomic_compare_exchange_strong_explicit(
        &xplayer->idle_start_ts,
        &expected,
        now,
        memory_order_acq_rel,
        memory_order_acquire);
}

void
xqc_player_idle_end(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return;

    uint64_t start = atomic_exchange_explicit(&xplayer->idle_start_ts,
                                              0, memory_order_acq_rel);
    if (!start) return;

    uint64_t now = xplayer_now_usec();
    if (now <= start) return;

    uint64_t idle_usec = now - start;
    atomic_fetch_add_explicit(&xplayer->idle_time_usec, idle_usec,
                              memory_order_acq_rel);
}

double
xqc_player_get_idle_time_s(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return 0.0;

    uint64_t idle_usec = atomic_load_explicit(&xplayer->idle_time_usec,
                                              memory_order_acquire);
    uint64_t start = atomic_load_explicit(&xplayer->idle_start_ts,
                                          memory_order_acquire);
    if (start) {
        uint64_t now = xplayer_now_usec();
        if (now > start) {
            idle_usec += now - start;
        }
    }

    return (double)idle_usec / 1e6;
}

static void
xqc_player_send_pending_chunks_task(void *user_data)
{
    xqc_player_ctx_t *xplayer = (xqc_player_ctx_t *)user_data;
    if (xqc_player_needs_request_replenish(xplayer)) {
        (void)xqc_player_send_pending_chunks(xplayer);
    }
}

static void
xqc_player_send_one_pending_chunk_task(void *user_data)
{
    xqc_player_ctx_t *xplayer = (xqc_player_ctx_t *)user_data;
    (void)xqc_player_send_one_pending_chunk(xplayer);
}

static void
xqc_player_post_send_task(xqc_player_ctx_t *xplayer,
                          xqc_downloader_task_pt task)
{
    if (!xplayer || !xplayer->downloader) return;

    if (xqc_downloader_post(xplayer->downloader, task, xplayer) < 0)
    {
        LOGE("XPlayer", "post pending chunk send failed");
    }
}

static void
xqc_player_post_pending_chunks(xqc_player_ctx_t *xplayer)
{
    xqc_player_post_send_task(xplayer, xqc_player_send_pending_chunks_task);
}

void
xqc_player_post_one_pending_chunk(xqc_player_ctx_t *xplayer)
{
    xqc_player_post_send_task(xplayer, xqc_player_send_one_pending_chunk_task);
}

static void
xqc_player_retry_sleep(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return;

    xqc_usec_t target = xplayer_now_usec() + XQC_PLAYER_REQUEST_RETRY_INTERVAL_USEC;
    for (;;) {
        if (atomic_load_explicit(&xplayer->retry_thread_stop,
                                 memory_order_acquire))
        {
            return;
        }

        xqc_usec_t now = xplayer_now_usec();
        if (now >= target) {
            return;
        }

        xqc_usec_t remain = target - now;
        if (remain > 10000) {
            remain = 10000;
        }
        usleep((useconds_t)remain);
    }
}

static void *
xqc_player_retry_thread(void *arg)
{
    xqc_player_ctx_t *xplayer = (xqc_player_ctx_t *)arg;
    if (!xplayer) return NULL;

    while (!atomic_load_explicit(&xplayer->retry_thread_stop,
                                 memory_order_acquire))
    {
        xqc_player_retry_sleep(xplayer);
        if (atomic_load_explicit(&xplayer->retry_thread_stop,
                                 memory_order_acquire))
        {
            break;
        }

        if (xqc_player_needs_request_replenish(xplayer)) {
            xqc_player_post_pending_chunks(xplayer);
        }
    }

    return NULL;
}

int
xqc_player_start_retry_thread(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return -1;

    if (atomic_load_explicit(&xplayer->retry_thread_started,
                             memory_order_acquire))
    {
        return 0;
    }

    atomic_store_explicit(&xplayer->retry_thread_stop, 0, memory_order_release);
    int rc = pthread_create(&xplayer->retry_tid, NULL,
                            xqc_player_retry_thread, xplayer);
    if (rc != 0) {
        LOGE("XPlayer", "retry thread create failed: %s", strerror(rc));
        return -1;
    }

    atomic_store_explicit(&xplayer->retry_thread_started,
                          1, memory_order_release);
    return 0;
}

void
xqc_player_stop_retry_thread(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return;

    if (!atomic_load_explicit(&xplayer->retry_thread_started,
                              memory_order_acquire))
    {
        return;
    }

    atomic_store_explicit(&xplayer->retry_thread_stop, 1, memory_order_release);
    pthread_join(xplayer->retry_tid, NULL);
    atomic_store_explicit(&xplayer->retry_thread_started,
                          0, memory_order_release);
}
