#ifndef XQC_ALLOCATION_WORKER_H
#define XQC_ALLOCATION_WORKER_H

#include <stdint.h>
#include <stddef.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>

#include "xplayer_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XQC_SMDP_DEFAULT_RUNTIME_USEC 30000ULL

    typedef void (*xqc_allocation_async_done_pt)(xqc_player_ctx_t *xplayer,
                                                 void *user_data);

    typedef struct xqc_allocation_async_s {
        pthread_t tid;

        sem_t sem;

        _Atomic int started;
        _Atomic int stop;

        _Atomic uint32_t interval_ms;

        _Atomic(uintptr_t) xplayer_ptr;
        _Atomic(uintptr_t) out_alloc_ptr;
        _Atomic size_t     total_bw;
        _Atomic uint64_t   seq;
        _Atomic uint64_t   effective_delay_usec;

        _Atomic size_t     done_bw;
        _Atomic uint64_t   done_seq;
        _Atomic uint64_t   runtime_avg_usec;

        xqc_allocation_async_done_pt done_cb;
        void                        *done_user_data;
    } xqc_allocation_async_t;

    int  xqc_allocation_async_init(xqc_allocation_async_t *a, xqc_player_ctx_t *xplayer, const double *out_allocation);
    /* interval_ms == 0 keeps the worker event-driven only. */
    int  xqc_allocation_async_start(xqc_allocation_async_t *a, uint32_t interval_ms);
    int  xqc_allocation_async_stop(xqc_allocation_async_t *a);
    void xqc_allocation_async_destroy(xqc_allocation_async_t *a);

    int xqc_allocation_async_update(xqc_allocation_async_t *a,
                                    size_t total_bw,
                                    uint64_t effective_delay_usec);
    uint64_t xqc_allocation_async_avg_runtime_usec(xqc_allocation_async_t *a);

    void xqc_allocation_async_set_done_callback(
        xqc_allocation_async_t *a,
        xqc_allocation_async_done_pt cb,
        void *user_data);

    /* immediate wakeup (run ASAP) */
    void xqc_allocation_async_wakeup(xqc_allocation_async_t *a);

    int xqc_allocation_async_get_done(
        xqc_allocation_async_t *a,
        size_t *done_bw,
        uint64_t *done_seq);

#ifdef __cplusplus
}
#endif

#endif /* XQC_ALLOCATION_WORKER_H */
