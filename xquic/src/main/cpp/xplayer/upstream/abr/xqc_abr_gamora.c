#include "xqc_abr_gamora.h"

#include "xplayer_ctx.h"
#include "xplayer_log.h"
#include "xqc_abr_util.h"
#include "xqc_request_queue.h"

int
xqc_abr_select_gamora(xqc_player_ctx_t *player)
{
    if (!player) return 0;

    xqc_request_queue_t *q = &player->request_queue;
    int assigned = 0;
    if (q->data && q->capacity > 0) {
        for (size_t i = 0; i < q->size; ++i) {
            size_t idx = (q->head + i) % q->capacity;
            xqc_request_state_t *req = &q->data[idx];
            if (req->rep_index >= 0) {
                xqc_abr_prepare_request_first_frame(player, req);
                assigned++;
            }
        }
    }

    LOGI("GamoraABR", "assigned=%d", assigned);
    return assigned;
}
