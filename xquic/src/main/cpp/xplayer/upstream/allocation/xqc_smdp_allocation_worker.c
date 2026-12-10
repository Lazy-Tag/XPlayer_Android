/* =========================
 * xqc_allocation_worker.c
 * ========================= */
#include "xqc_smdp_allocation_worker.h"

#include <errno.h>
#include <inttypes.h>
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>
#include <time.h>

#include "xplayer_ctx.h"
#include "xplayer_log.h"
#include "xplayer_util.h"
#include "xqc_smdp_allocation.h"

/* ---------- worker loop ---------- */

static void
alloc_worker_reset_deadline(struct timespec *deadline, uint32_t interval_ms)
{
    clock_gettime(CLOCK_REALTIME, deadline);
    deadline->tv_sec += (time_t)(interval_ms / 1000);
    deadline->tv_nsec += (long)(interval_ms % 1000) * 1000000L;
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_sec++;
        deadline->tv_nsec -= 1000000000L;
    }
}

static int
alloc_worker_deadline_expired(const struct timespec *deadline)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return now.tv_sec > deadline->tv_sec
        || (now.tv_sec == deadline->tv_sec
            && now.tv_nsec >= deadline->tv_nsec);
}

/* Returns 1 for a periodic trigger, 0 for an event trigger, and -1 on error. */
static int
alloc_worker_wait(xqc_allocation_async_t *a, uint32_t interval_ms,
                  struct timespec *deadline)
{
    for (;;) {
        int rc = interval_ms > 0
            ? sem_timedwait(&a->sem, deadline)
            : sem_wait(&a->sem);
        if (rc == 0) {
            return 0;
        }
        if (errno == EINTR) {
            continue;
        }
        if (interval_ms > 0 && errno == ETIMEDOUT) {
            return 1;
        }
        return -1;
    }
}

static void*
alloc_worker_loop(void *arg)
{
    xqc_allocation_async_t *a = (xqc_allocation_async_t*)arg;
    uint64_t last_seq = 0;
    uint32_t interval_ms =
        atomic_load_explicit(&a->interval_ms, memory_order_relaxed);
    struct timespec deadline = {0};
    if (interval_ms > 0) {
        alloc_worker_reset_deadline(&deadline, interval_ms);
    }

    for (;;) {
        int periodic = alloc_worker_wait(a, interval_ms, &deadline);
        if (periodic < 0) {
            LOGW("SMDP", "allocation worker wait failed: %s",
                 strerror(errno));
            break;
        }

        if (atomic_load_explicit(&a->stop, memory_order_relaxed)) {
            break;
        }

        /* snapshot inputs (no locks) */
        xqc_player_ctx_t *xplayer =
            (xqc_player_ctx_t*)(uintptr_t)atomic_load_explicit(&a->xplayer_ptr, memory_order_relaxed);

        double *out_alloc =
            (double*)(uintptr_t)atomic_load_explicit(&a->out_alloc_ptr, memory_order_relaxed);

        size_t bw = atomic_load_explicit(&a->total_bw, memory_order_relaxed);
        uint64_t seq = atomic_load_explicit(&a->seq, memory_order_relaxed);
        uint64_t effective_delay_usec =
            atomic_load_explicit(&a->effective_delay_usec,
                                 memory_order_relaxed);
        if (seq == 0 || (!periodic && seq == last_seq)) {
            if (periodic) {
                alloc_worker_reset_deadline(&deadline, interval_ms);
            }
            continue;
        }
        last_seq = seq;

        if (xplayer && out_alloc && bw > 0) {
            if (interval_ms > 0) {
                alloc_worker_reset_deadline(&deadline, interval_ms);
            }
            uint64_t req_seq =
                atomic_load_explicit(&xplayer->next_request_seq,
                                     memory_order_acquire);
            uint64_t active_epoch =
                atomic_load_explicit(&xplayer->active_request_epoch,
                                     memory_order_acquire);
            int curr_index =
                atomic_load_explicit(&xplayer->curr_index,
                                     memory_order_acquire);
            double tmp[VIDEO_SIZE] = {0};
            xqc_usec_t start = xplayer_now_usec();
            (void)xqc_player_allocate_bandwidth_smdp(
                xplayer, (double)bw, tmp, xplayer->config.smdp_horizon,
                (double)effective_delay_usec / 1e6);

            uint64_t cost_usec = xplayer_now_usec() - start;
            uint64_t old_avg =
                atomic_load_explicit(&a->runtime_avg_usec,
                                     memory_order_relaxed);
            if (old_avg == 0) {
                old_avg = XQC_SMDP_DEFAULT_RUNTIME_USEC;
            }
            uint64_t new_avg = (old_avg * 7 + cost_usec) / 8;
            atomic_store_explicit(&a->runtime_avg_usec, new_avg,
                                  memory_order_relaxed);

            uint64_t latest_seq =
                atomic_load_explicit(&a->seq, memory_order_acquire);
            uint64_t latest_req_seq =
                atomic_load_explicit(&xplayer->next_request_seq,
                                     memory_order_acquire);
            uint64_t latest_active_epoch =
                atomic_load_explicit(&xplayer->active_request_epoch,
                                     memory_order_acquire);
            int latest_curr =
                atomic_load_explicit(&xplayer->curr_index,
                                     memory_order_acquire);

            /*
             * SMDP runs asynchronously over live player state. If playback
             * switches or a new request is issued while this solve is running,
             * the result describes the old stream set and must not overwrite
             * the current allocation.
             */
            if (!atomic_load_explicit(&a->stop, memory_order_relaxed)
                && latest_seq == seq
                && latest_req_seq == req_seq
                && latest_active_epoch == active_epoch
                && latest_curr == curr_index)
            {
                memcpy(out_alloc, tmp, VIDEO_SIZE * sizeof(double));
                atomic_store_explicit(&a->done_bw, bw, memory_order_relaxed);
                atomic_store_explicit(&a->done_seq, seq, memory_order_relaxed);
                if (a->done_cb) {
                    a->done_cb(xplayer, a->done_user_data);
                }
            } else {
                LOGD("SMDP",
                     "discard stale allocation: seq=%" PRIu64 "/%" PRIu64
                     " req=%" PRIu64 "/%" PRIu64
                     " active=%" PRIu64 "/%" PRIu64 " curr=%d/%d",
                     seq, latest_seq, req_seq, latest_req_seq,
                     active_epoch, latest_active_epoch,
                     curr_index, latest_curr);
            }

            /* A solve longer than one interval misses that periodic tick. Do
             * not queue a catch-up solve; restart the interval from now. */
            if (interval_ms > 0
                && alloc_worker_deadline_expired(&deadline))
            {
                alloc_worker_reset_deadline(&deadline, interval_ms);
            }

        } else if (periodic) {
            alloc_worker_reset_deadline(&deadline, interval_ms);
        }
    }

    return NULL;
}

/* ---------- public API ---------- */

int xqc_allocation_async_init(xqc_allocation_async_t *a,
    xqc_player_ctx_t *xplayer,
    const double *out_allocation)
{
    if (!a) return -1;
    memset(a, 0, sizeof(*a));

    if (sem_init(&a->sem, 0, 0) != 0) {
        return -1;
    }

    atomic_store(&a->started, 0);
    atomic_store(&a->stop, 0);
    atomic_store(&a->interval_ms, 0);

    atomic_store(&a->xplayer_ptr, (uintptr_t)xplayer);
    atomic_store(&a->out_alloc_ptr, (uintptr_t)out_allocation);
    atomic_store(&a->total_bw, 0);
    atomic_store(&a->seq, 0);
    atomic_store(&a->effective_delay_usec, 0);

    atomic_store(&a->done_bw, 0);
    atomic_store(&a->done_seq, 0);
    atomic_store(&a->runtime_avg_usec, XQC_SMDP_DEFAULT_RUNTIME_USEC);
    a->done_cb = NULL;
    a->done_user_data = NULL;

    return 0;
}

int xqc_allocation_async_start(xqc_allocation_async_t *a, uint32_t interval_ms)
{
    if (!a) return -1;

    int started = atomic_load_explicit(&a->started, memory_order_relaxed);
    if (started) return 0;

    atomic_store_explicit(&a->stop, 0, memory_order_relaxed);
    atomic_store_explicit(&a->interval_ms, interval_ms, memory_order_relaxed);
    atomic_store_explicit(&a->started, 1, memory_order_relaxed);

    if (pthread_create(&a->tid, NULL, alloc_worker_loop, a) != 0) {
        atomic_store_explicit(&a->started, 0, memory_order_relaxed);
        return -1;
    }
    return 1;
}

int xqc_allocation_async_stop(xqc_allocation_async_t *a)
{
    if (!a) return -1;

    int started = atomic_load_explicit(&a->started, memory_order_relaxed);
    if (!started) return 0;

    atomic_store_explicit(&a->stop, 1, memory_order_relaxed);

    /* wake immediately */
    (void)sem_post(&a->sem);

    pthread_join(a->tid, NULL);

    atomic_store_explicit(&a->started, 0, memory_order_relaxed);
    return 1;
}

void xqc_allocation_async_destroy(xqc_allocation_async_t *a)
{
    if (!a) return;
    (void)xqc_allocation_async_stop(a);
    sem_destroy(&a->sem);
}

int xqc_allocation_async_update(
    xqc_allocation_async_t *a,
    size_t total_bw,
    uint64_t effective_delay_usec)
{
    if (!a) return -1;

    atomic_store_explicit(&a->total_bw, total_bw, memory_order_relaxed);
    atomic_store_explicit(&a->effective_delay_usec, effective_delay_usec,
                          memory_order_relaxed);

    /* bump seq */
    atomic_fetch_add_explicit(&a->seq, 1, memory_order_relaxed);

    return 1;
}

uint64_t
xqc_allocation_async_avg_runtime_usec(xqc_allocation_async_t *a)
{
    if (!a) return XQC_SMDP_DEFAULT_RUNTIME_USEC;

    uint64_t avg = atomic_load_explicit(&a->runtime_avg_usec,
                                        memory_order_relaxed);
    return avg > 0 ? avg : XQC_SMDP_DEFAULT_RUNTIME_USEC;
}

void xqc_allocation_async_set_done_callback(
    xqc_allocation_async_t *a,
    xqc_allocation_async_done_pt cb,
    void *user_data)
{
    if (!a) return;

    a->done_cb = cb;
    a->done_user_data = user_data;
}

void xqc_allocation_async_wakeup(xqc_allocation_async_t *a)
{
    if (!a) return;
    sem_post(&a->sem);
}

int xqc_allocation_async_get_done(
    xqc_allocation_async_t *a,
    size_t *done_bw,
    uint64_t *done_seq)
{
    if (!a) return 0;
    uint64_t s = atomic_load_explicit(&a->done_seq, memory_order_relaxed);
    if (done_bw)  *done_bw  = atomic_load_explicit(&a->done_bw, memory_order_relaxed);
    if (done_seq) *done_seq = s;
    return s != 0;
}
