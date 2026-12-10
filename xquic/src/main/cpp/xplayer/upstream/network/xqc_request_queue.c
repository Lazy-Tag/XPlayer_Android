#include "xqc_request_queue.h"
#include <stdlib.h>  /* malloc, free */

/* 初始化队列 */
int
xqc_request_queue_init(xqc_request_queue_t *q, size_t capacity)
{
    if (q == NULL || capacity == 0) {
        return -1;
    }

    q->data = (xqc_request_state_t *)malloc(
        sizeof(xqc_request_state_t) * capacity
    );
    if (q->data == NULL) {
        return -1;
    }

    q->capacity = capacity;
    q->head     = 0;
    q->tail     = 0;
    q->size     = 0;
    return 0;
}

/* 销毁队列 */
void
xqc_request_queue_destroy(xqc_request_queue_t *q)
{
    if (q == NULL) {
        return;
    }

    if (q->data) {
        free(q->data);
        q->data = NULL;
    }

    q->capacity = 0;
    q->head     = 0;
    q->tail     = 0;
    q->size     = 0;
}

/* 判空 */
int
xqc_request_queue_is_empty(const xqc_request_queue_t *q)
{
    if (q == NULL) {
        return 1;
    }
    return (q->size == 0);
}

/* 判满 */
int
xqc_request_queue_is_full(const xqc_request_queue_t *q)
{
    if (q == NULL) {
        return 0;
    }
    return (q->size == q->capacity);
}

/* 入队：在 tail 写一个元素，然后 tail = (tail+1) % capacity */
int
xqc_request_queue_enqueue(xqc_request_queue_t *q,
                          const xqc_request_state_t *val)
{
    if (q == NULL || val == NULL) {
        return -1;
    }

    if (xqc_request_queue_is_full(q)) {
        return -1;  /* 队满 */
    }

    q->data[q->tail] = *val;  /* 按值拷贝整个结构体 */
    q->tail = (q->tail + 1) % q->capacity;
    q->size++;
    return 0;
}

/* 出队：从 head 读一个元素，然后 head = (head+1) % capacity */
int
xqc_request_queue_dequeue(xqc_request_queue_t *q,
                          xqc_request_state_t *out)
{
    if (q == NULL || xqc_request_queue_is_empty(q)) {
        return -1;
    }

    if (out != NULL) {
        *out = q->data[q->head];
    }

    q->head = (q->head + 1) % q->capacity;
    q->size--;
    return 0;
}

int
xqc_request_queue_remove(xqc_request_queue_t *q,
                         size_t pos,
                         xqc_request_state_t *out)
{
    if (q == NULL || q->data == NULL || q->capacity == 0) {
        return -1;
    }
    if (pos >= q->size) {
        return -1;
    }

    size_t idx = (q->head + pos) % q->capacity;
    if (out != NULL) {
        *out = q->data[idx];
    }

    for (size_t i = pos; i + 1 < q->size; ++i) {
        size_t cur = (q->head + i) % q->capacity;
        size_t next = (q->head + i + 1) % q->capacity;
        q->data[cur] = q->data[next];
    }

    q->tail = (q->tail + q->capacity - 1) % q->capacity;
    q->size--;
    return 0;
}

/* 查看队头但不删除 */
int
xqc_request_queue_front(const xqc_request_queue_t *q,
                        xqc_request_state_t *out)
{
    if (q == NULL || xqc_request_queue_is_empty(q) || out == NULL) {
        return -1;
    }

    *out = q->data[q->head];
    return 0;
}
