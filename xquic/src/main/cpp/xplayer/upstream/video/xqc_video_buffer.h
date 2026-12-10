#ifndef XQC_VIDEO_BUFFER_H
#define XQC_VIDEO_BUFFER_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct xqc_player_buffer_s {
    uint8_t *data;       /* 环形缓冲区 */
    size_t   cap;        /* 容量 */
    _Atomic size_t head; /* 写者索引 */
    _Atomic size_t tail; /* 读者索引 */
} xqc_player_buffer_t;

int    xqc_player_buffer_init(xqc_player_buffer_t *b, size_t capacity);
void   xqc_player_buffer_destroy(xqc_player_buffer_t *b);
size_t xqc_player_buffer_write(xqc_player_buffer_t *b, const uint8_t *src,
                               size_t len);
size_t xqc_player_buffer_read(xqc_player_buffer_t *b, uint8_t *dst,
                              size_t len);

#endif /* XQC_VIDEO_BUFFER_H */