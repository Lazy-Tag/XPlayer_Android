#include "xqc_mpd.h"
#include "xplayer_ctx.h"

/*
 * The SMDP host unit test builds without libxml2 because it creates its MPD
 * fixtures in memory. Keep the adaptation-set selector identical to the
 * production parser while leaving XML parsing to the Android integration
 * build and its pinned libxml2 artifact.
 */
const xqc_mpd_adaptation_set_t *
xqc_mpd_video_adaptation_set_const(const xqc_mpd_ctx_t *mpd)
{
    if (!mpd || mpd->period_count <= 0 || !mpd->periods) return NULL;

    const xqc_mpd_period_t *period = &mpd->periods[0];
    if (period->adaptation_set_count <= 0 || !period->adaptation_sets) {
        return NULL;
    }
    for (int i = 0; i < period->adaptation_set_count; ++i) {
        const xqc_mpd_adaptation_set_t *adaptation =
            &period->adaptation_sets[i];
        for (int j = 0; j < adaptation->representation_count; ++j) {
            const xqc_mpd_representation_t *representation =
                &adaptation->representations[j];
            if (representation->width > 0 || representation->height > 0) {
                return adaptation;
            }
        }
    }
    return &period->adaptation_sets[0];
}

xqc_mpd_adaptation_set_t *
xqc_mpd_video_adaptation_set(xqc_mpd_ctx_t *mpd)
{
    return (xqc_mpd_adaptation_set_t *)
        xqc_mpd_video_adaptation_set_const(mpd);
}

/* Mirror the production accessor without pulling xplayer_init.c and its
 * downloader/libxml2 dependency graph into the in-memory SMDP host tests. */
xqc_mpd_ctx_t *
xqc_player_mpd_for_video(const xqc_player_ctx_t *player, int video_index)
{
    if (!player || video_index < 0 || video_index >= VIDEO_SIZE) return NULL;
    if (video_index == 0 || player->source_count == 0
        || (size_t)video_index >= player->source_count) {
        return player->mpd;
    }
    return player->source_mpds[video_index];
}
