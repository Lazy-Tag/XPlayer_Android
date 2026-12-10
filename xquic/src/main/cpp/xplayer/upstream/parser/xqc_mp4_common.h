#ifndef XQC_MP4_COMMON_H
#define XQC_MP4_COMMON_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- 辅助函数 ---------- */
uint32_t xqc_be32(const uint8_t *p);

uint64_t xqc_be64(const uint8_t *p);

#endif /* XQC_MP4_COMMON_H */