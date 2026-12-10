/* Exercise the exact private task queue implementation without networking. */
#include "../../upstream/network/xqc_downloader.c"

#include <assert.h>
#include <errno.h>

#define LIFECYCLE_ROUNDS 100

typedef struct owned_task_context_s {
    int *discard_count;
} owned_task_context_t;

static void
noop_task(void *opaque)
{
    (void)opaque;
}

static void
discard_owned_task(void *opaque)
{
    owned_task_context_t *context = (owned_task_context_t *)opaque;
    assert(context != NULL && context->discard_count != NULL);
    (*context->discard_count)++;
    free(context);
}

static void
init_queue(xqc_downloader_t *downloader)
{
    memset(downloader, 0, sizeof(*downloader));
    downloader->wake_pipe[0] = -1;
    downloader->wake_pipe[1] = -1;
    assert(pthread_mutex_init(&downloader->task_lock, NULL) == 0);
    downloader->task_lock_inited = 1;
    assert(pipe(downloader->wake_pipe) == 0);
    assert(xqc_dl_set_nonblocking(downloader->wake_pipe[0]) == 0);
    assert(xqc_dl_set_nonblocking(downloader->wake_pipe[1]) == 0);
}

static void
destroy_queue(xqc_downloader_t *downloader)
{
    xqc_dl_free_pending_tasks(downloader);
    if (downloader->wake_pipe[0] >= 0) close(downloader->wake_pipe[0]);
    if (downloader->wake_pipe[1] >= 0) close(downloader->wake_pipe[1]);
    pthread_mutex_destroy(&downloader->task_lock);
}

int
main(void)
{
    int marker = 7;
    xqc_downloader_t downloader;
    init_queue(&downloader);
    assert(xqc_downloader_post(&downloader, noop_task, &marker) == 0);
    assert(downloader.task_head != NULL && downloader.task_tail != NULL);
    destroy_queue(&downloader);

    /* A full nonblocking pipe is still accepted: an existing byte will wake
     * the owner, which drains the whole task batch. */
    init_queue(&downloader);
    uint8_t byte = 1;
    while (write(downloader.wake_pipe[1], &byte, sizeof(byte)) > 0) {}
    assert(errno == EAGAIN || errno == EWOULDBLOCK);
    assert(xqc_downloader_post(&downloader, noop_task, &marker) == 0);
    assert(downloader.task_head != NULL && downloader.task_tail != NULL);
    destroy_queue(&downloader);

    /* Fatal wake failure must unlink the newly queued node before returning
     * failure, so a caller may free its user_ctx without a later callback. */
    init_queue(&downloader);
    int closed_write_fd = downloader.wake_pipe[1];
    assert(close(closed_write_fd) == 0);
    assert(xqc_downloader_post(&downloader, noop_task, &marker) == -1);
    assert(downloader.task_head == NULL && downloader.task_tail == NULL);
    assert(marker == 7);
    downloader.wake_pipe[1] = -1;
    destroy_queue(&downloader);

    /* Heap-owned tasks must release their context when teardown discards a
     * successfully queued callback.  Repeat in one process so ASan also sees
     * the same lifecycle pattern as repeated Android sessions. */
    int discard_count = 0;
    for (int round = 0; round < LIFECYCLE_ROUNDS; ++round) {
        init_queue(&downloader);
        owned_task_context_t *context =
            (owned_task_context_t *)calloc(1, sizeof(*context));
        assert(context != NULL);
        context->discard_count = &discard_count;
        assert(xqc_downloader_post_internal(
                   &downloader, noop_task, context, discard_owned_task) == 0);
        assert(downloader.task_head != NULL && downloader.task_tail != NULL);
        destroy_queue(&downloader);
        assert(discard_count == round + 1);
    }

    /* Lock the production network-update call site to owned-task posting.
     * LeakSanitizer catches the context if a future edit drops its discard
     * callback; seeded cancel tasks use the same internal helper. */
    init_queue(&downloader);
    assert(xqc_downloader_update_network(
               &downloader, 0, 1,
               UINT64_C(0xabc0000000000001)) == 0);
    destroy_queue(&downloader);
    return 0;
}
