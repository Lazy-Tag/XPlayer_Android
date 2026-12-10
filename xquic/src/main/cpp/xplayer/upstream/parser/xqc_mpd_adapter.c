#include "xqc_mpd.h"

#include "xplayer_log.h"

#include <pthread.h>

#if XPLAYER_HAS_LIBXML2
xqc_mpd_ctx_t *xqc_mpd_libxml2_parse(uint8_t *content, size_t content_len);
void xqc_mpd_libxml2_free(xqc_mpd_ctx_t *mpd);
#endif

static pthread_mutex_t g_xqc_mpd_adapter_lock = PTHREAD_MUTEX_INITIALIZER;
static xqc_mpd_parse_adapter_pt g_xqc_mpd_parse_adapter;
static xqc_mpd_free_adapter_pt g_xqc_mpd_free_adapter;

int
xqc_mpd_set_parser_adapter(xqc_mpd_parse_adapter_pt parse_adapter,
                           xqc_mpd_free_adapter_pt free_adapter)
{
    if ((parse_adapter == NULL) != (free_adapter == NULL)) {
        return -1;
    }

    pthread_mutex_lock(&g_xqc_mpd_adapter_lock);
    g_xqc_mpd_parse_adapter = parse_adapter;
    g_xqc_mpd_free_adapter = free_adapter;
    pthread_mutex_unlock(&g_xqc_mpd_adapter_lock);
    return 0;
}

xqc_mpd_ctx_t *
parse_mpd(uint8_t *content, size_t content_len)
{
    pthread_mutex_lock(&g_xqc_mpd_adapter_lock);
    xqc_mpd_parse_adapter_pt adapter = g_xqc_mpd_parse_adapter;
    pthread_mutex_unlock(&g_xqc_mpd_adapter_lock);

    if (adapter) {
        return adapter(content, content_len);
    }

#if XPLAYER_HAS_LIBXML2
    return xqc_mpd_libxml2_parse(content, content_len);
#else
    (void)content;
    (void)content_len;
    LOGE("MPD", "no MPD parser: package libxml2 or install an adapter");
    return NULL;
#endif
}

void
free_mpd(xqc_mpd_ctx_t *mpd)
{
    if (!mpd) {
        return;
    }

    pthread_mutex_lock(&g_xqc_mpd_adapter_lock);
    xqc_mpd_free_adapter_pt adapter = g_xqc_mpd_free_adapter;
    pthread_mutex_unlock(&g_xqc_mpd_adapter_lock);

    if (adapter) {
        adapter(mpd);
        return;
    }

#if XPLAYER_HAS_LIBXML2
    xqc_mpd_libxml2_free(mpd);
#else
    LOGE("MPD", "cannot dispose MPD without its parser adapter");
#endif
}
