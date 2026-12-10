#ifndef XQC_MP4_BOX_H
#define XQC_MP4_BOX_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xqc_mp4_common.h"

#define MOOV_INDEX 1

typedef struct xqc_box_s {
    char type[5];           /* "ftyp" "moov" ... '\0'  */
    uint64_t size;          /* 含 header 的总长度      */
    const uint8_t *payload; /* header 之后的原生字节   */
    size_t payload_size;    /* = size - header_len     */

    struct xqc_box_s **children; /* container 的子盒子      */
    size_t child_count;
} xqc_box_t;

int  xqc_box_parse_init(const uint8_t *buf, size_t len, xqc_box_t ***roots,
                        size_t *root_cnt);
void xqc_box_free(xqc_box_t **roots, size_t root_cnt);

xqc_box_t *xqc_box_child(xqc_box_t *parent, const char *type);
xqc_box_t *xqc_box_path(xqc_box_t *start, const char **path, int depth);

void dump_tree(xqc_box_t *b, int indent);

#endif /* XQC_MP4_BOX_H */