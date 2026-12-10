#include "../tests/platform.h"

#include "xplayer_consumer.h"
#include "xplayer_ctx.h"
#include "xplayer_idle_checker.h"
#include "xplayer_init.h"
#include "xplayer_log.h"
#include "xplayer_request.h"
#include "xqc_args.h"
#include "xqc_downloader.h"
#include "xqc_smdp_allocation_worker.h"

#include <stdlib.h>

int
main(int argc, char *argv[])
{
    int rc = 0;

    xqc_platform_init_env();

    xqc_player_client_args_t *args =
        (xqc_player_client_args_t *)calloc(1, sizeof(xqc_player_client_args_t));
    if (!args) {
        LOGE("Main", "alloc args failed");
        return -1;
    }

    xqc_player_init_args(args);
    xqc_player_parse_args(argc, argv, args);

    xqc_player_ctx_t *xplayer = xqc_player_create(args);
    if (!xplayer) {
        LOGE("XPlayer", "XPlayer create failed!");
        free(args);
        return -1;
    }

    if (xqc_player_mpd_init(xplayer) < 0) {
        LOGE("XPlayer", "XPlayer MPD init failed!");
        rc = -1;
        goto end;
    }

    if (xqc_player_video_init(xplayer) < 0) {
        LOGE("XPlayer", "XPlayer video init failed!");
        rc = -1;
        goto end;
    }

    xqc_player_start_consumer(xplayer);

    if (xplayer->config.enable_smdp_allocation) {
        if (xqc_allocation_async_start(
                &xplayer->alloc_async, XQC_SMDP_RUN_INTERVAL_MS) < 0)
        {
            LOGW("SMDP", "failed to start async allocation worker");
        }
    }

    xqc_downloader_set_break_on_idle(xplayer->downloader, 0);

    if (xqc_player_start_retry_thread(xplayer) < 0) {
        LOGW("XPlayer", "retry thread disabled");
    }

    xqc_player_idle_begin(xplayer);
    if (xqc_player_send_pending_chunks(xplayer)) {
        LOGE("XPlayer", "Video chunk send failed");
        rc = -1;
        goto end;
    }

    xqc_downloader_run(xplayer->downloader);

    for (;;) {;}

end:
    xqc_player_destroy(xplayer);
    free(args);
    return rc;
}
