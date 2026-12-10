#ifndef XQC_REQUEST_QUEUE_H
#define XQC_REQUEST_QUEUE_H

#include <stddef.h>  /* size_t */

#define MAX_QUEUE_SIZE         10

/* 你给的状态结构体 */
typedef struct {
    int    video_index;
    int    chunk_index;
    int    rep_index;
    int    is_inflight;
    size_t request_size;
    double duration;
    double play_prob;
    size_t first_frame_request_size;
    double first_frame_duration;
    int    first_frame_ready;
} xqc_request_state_t;

/* 队列结构体：循环数组实现 */
typedef struct {
    xqc_request_state_t  *data;    /* 存放元素的数组 */
    size_t                capacity; /* 最大容量（元素个数） */
    size_t                head;     /* 队头下标 */
    size_t                tail;     /* “下一个写入位置”的下标 */
    size_t                size;     /* 当前元素个数 */
} xqc_request_queue_t;

/**
 * 初始化队列
 * @param q        队列指针
 * @param capacity 容量（最多能存多少个 xqc_request_state_t）
 * @return 0 成功，非 0 失败
 */
int xqc_request_queue_init(xqc_request_queue_t *q, size_t capacity);

/**
 * 释放队列内部内存
 */
void xqc_request_queue_destroy(xqc_request_queue_t *q);

/**
 * 判空
 * @return 1 为空，0 非空
 */
int xqc_request_queue_is_empty(const xqc_request_queue_t *q);

/**
 * 判满
 * @return 1 为满，0 未满
 */
int xqc_request_queue_is_full(const xqc_request_queue_t *q);

/**
 * 入队
 * @param q   队列
 * @param val 要入队的元素（按值拷贝）
 * @return 0 成功，-1 队满或参数非法
 */
int xqc_request_queue_enqueue(xqc_request_queue_t *q,
                              const xqc_request_state_t *val);

/**
 * 出队
 * @param q   队列
 * @param out 用于接收队头元素的指针，可为 NULL（只丢弃）
 * @return 0 成功，-1 队空或参数非法
 */
int xqc_request_queue_dequeue(xqc_request_queue_t *q,
                              xqc_request_state_t *out);

/**
 * 删除从队头开始数的第 pos 个元素，并保持其余元素顺序
 * @param q   队列
 * @param pos 逻辑下标，0 表示队头
 * @param out 用于接收被删除元素的指针，可为 NULL
 * @return 0 成功，-1 参数非法或越界
 */
int xqc_request_queue_remove(xqc_request_queue_t *q,
                             size_t pos,
                             xqc_request_state_t *out);

/**
 * 查看队头元素但不弹出
 * @param q   队列
 * @param out 用于接收队头元素的指针
 * @return 0 成功，-1 队空或参数非法
 */
int xqc_request_queue_front(const xqc_request_queue_t *q,
                            xqc_request_state_t *out);

#endif /* XQC_REQUEST_QUEUE_H */
