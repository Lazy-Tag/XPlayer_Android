#ifndef XPLAYER_UTIL_H
#define XPLAYER_UTIL_H

#include "xplayer_config.h"
#include "xplayer_types.h"

#include <stddef.h>
#include <stdio.h>
#include <xquic/xquic.h>

/* definition for connection */
#define DEFAULT_SERVER_ADDR "127.0.0.1"
#define DEFAULT_SERVER_PORT 8443

#define CIPHER_SUIT_LEN 256
#define TLS_GROUPS_LEN 64

#define PATH_LEN 1024
#define RESOURCE_LEN 1024
#define AUTHORITY_LEN 128
#define URL_LEN 1024

#define XQC_PACKET_TMP_BUF_LEN 1600
#define MAX_BUF_SIZE           65536
#define CONTENT_LENGTH         "content-length"

typedef enum cc_type_s {
    CC_TYPE_BBR,
    CC_TYPE_BBR2,
    CC_TYPE_CUBIC,
    CC_TYPE_RENO,
    CC_TYPE_COPA
} CC_TYPE;

typedef enum request_method_e {
    REQUEST_METHOD_GET,
    REQUEST_METHOD_POST,
} REQUEST_METHOD;

typedef enum xplayer_send_return_code_s {
    XPLAYER_OK,
    XPLAYER_BREAK,
    XPLAYER_ERROR,
} xplayer_return_code_t;

extern long xqc_random(void);
xqc_usec_t xplayer_now_usec(void);
xqc_usec_t xplayer_xquic_now_usec(void);

double clamp(double x, double lo, double hi);
double clamp01(double x);
double xqc_pos(double x);
double sigmoid(double x);
int xqc_max(int x, int y);
int xqc_min(int x, int y);

int xqc_player_download_video_count(const xqc_player_ctx_t *player);
int xqc_video_is_current(xqc_player_ctx_t *player, int video_index);
int xqc_replace_path(char *url_buf, size_t buf_size, const char *new_filename);
void xqc_fmt_time_ms(double seconds, char *buf, size_t n);
void xqc_fmt_bytes(unsigned long bytes, char *buf, size_t n);

#endif /* XPLAYER_UTIL_H */
