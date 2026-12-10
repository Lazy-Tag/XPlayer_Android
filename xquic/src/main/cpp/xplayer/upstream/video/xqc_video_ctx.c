#include "xplayer_ctx.h"
#include "xplayer_log.h"
#include "xqc_video_ctx.h"
#include "xqc_mp4_frag.h"
#include "xqc_mpd.h"
#include "xqc_video_switch_model.h"

static int
xqc_video_parse_chunk_info(xqc_video_ctx_t *video_ctx,
                           xqc_chunk_t *chunk,
                           uint8_t *buf,
                           size_t buf_len,
                           double *dur_time)
{
  if (!video_ctx || !chunk) return -1;
  if (chunk->chunk_info) {
    if (dur_time) *dur_time = chunk->chunk_info->duration;
    return 0;
  }

  xqc_box_t *moov = chunk->rep->mp4_box_roots[1];
  size_t moov_size;
  if ((chunk->chunk_info = xqc_mp4_get_chunk_info(moov, buf,
    buf_len, &moov_size, dur_time)) == NULL) {
    return -1;
  }

  return 0;
}

static int
xqc_video_chunk_init(xqc_video_ctx_t *video_ctx,
                     xqc_chunk_t* chunk,
                     uint8_t* buf,
                     size_t buf_len,
                     double *dur_time)
{
  if (xqc_video_parse_chunk_info(video_ctx, chunk, buf, buf_len,
                                 dur_time) < 0) {
    return -1;
  }

  if (!atomic_load_explicit(&chunk->first_frame_ready,
                            memory_order_acquire)) {
    atomic_store_explicit(&chunk->data.tail,
                          chunk->chunk_info->data_offset,
                          memory_order_release);
  }

  atomic_store_explicit(&chunk->state, XQC_CHUNK_INIT_FINISH,
                        memory_order_release);
  return 0;
}

void xqc_video_chunk_free(xqc_video_ctx_t *video_ctx, uint32_t chunk_idx) {
  xqc_chunk_t *chunk = video_ctx->chunks[chunk_idx];
  if (!chunk) return;

  xqc_player_buffer_destroy(&chunk->data);
  if (chunk->chunk_info) {
    free(chunk->chunk_info->frames);
    free(chunk->chunk_info);
  }
  free(chunk);

  video_ctx->chunks[chunk_idx] = NULL;
}

double
xqc_video_refresh_buffered_time(xqc_video_ctx_t *video_ctx,
                                double chunk_duration_s)
{
  if (!video_ctx) return 0.0;
  if (!video_ctx->chunks) {
    double buffered = video_ctx->buffered_time;
    if (!(buffered > 0.0) || !isfinite(buffered)) {
      buffered = video_ctx->video_ts - video_ctx->played_ts;
    }
    if (!(buffered > 0.0) || !isfinite(buffered)) {
      buffered = 0.0;
    }
    video_ctx->video_ts = video_ctx->played_ts + buffered;
    video_ctx->buffered_time = buffered;
    return buffered;
  }

  double chunk_dur = chunk_duration_s;
  if (!(chunk_dur > 1e-9) || !isfinite(chunk_dur)) {
    chunk_dur = video_ctx->player ? video_ctx->player->duration : 0.0;
  }
  if (!(chunk_dur > 1e-9) || !isfinite(chunk_dur)) {
    chunk_dur = XPLAYER_DURATION;
  }
  if (!(chunk_dur > 1e-9) || !isfinite(chunk_dur)) {
    double buffered = video_ctx->video_ts - video_ctx->played_ts;
    video_ctx->buffered_time =
        buffered > 0.0 && isfinite(buffered) ? buffered : 0.0;
    video_ctx->video_ts = video_ctx->played_ts + video_ctx->buffered_time;
    return video_ctx->buffered_time;
  }

  double played = video_ctx->played_ts;
  if (!isfinite(played) || played < 0.0) played = 0.0;

  int chunk_idx = (int)(played / chunk_dur);
  if (chunk_idx < 0) chunk_idx = 0;
  if (video_ctx->consumed_index >= 0
      && chunk_idx < video_ctx->consumed_index) {
    chunk_idx = video_ctx->consumed_index;
  }
  if (chunk_idx >= video_ctx->chunk_count) {
    video_ctx->video_ts = played;
    video_ctx->buffered_time = 0.0;
    return 0.0;
  }

  double cursor = played;
  for (int i = chunk_idx; i < video_ctx->chunk_count; ++i) {
    double chunk_start = (double)i * chunk_dur;
    if (chunk_start > cursor + 1e-9) break;

    xqc_chunk_t *chunk = video_ctx->chunks[i];
    if (!chunk) {
      if (i <= video_ctx->consumed_index) {
        cursor = fmax(cursor, chunk_start + chunk_dur);
        continue;
      }
      break;
    }

    double buffered = 0.0;
    if (chunk->chunk_info) {
      buffered = chunk->chunk_info->buffered_time;
    }
    if (xqc_chunk_state_is_downloaded(
            atomic_load_explicit(&chunk->state, memory_order_acquire))) {
      buffered = chunk_dur;
    }

    if (!isfinite(buffered) || buffered < 0.0) buffered = 0.0;
    if (buffered > chunk_dur) buffered = chunk_dur;
    if (!(buffered > 1e-9)) break;

    double chunk_end = chunk_start + buffered;
    if (chunk_end + 1e-9 < cursor) continue;
    cursor = fmax(cursor, chunk_end);
    if (buffered + 1e-9 < chunk_dur) break;
  }

  video_ctx->video_ts = cursor;
  double buffered = cursor - played;
  video_ctx->buffered_time =
      buffered > 0.0 && isfinite(buffered) ? buffered : 0.0;
  return video_ctx->buffered_time;
}

int xqc_video_update(xqc_video_ctx_t *video_ctx, size_t chunk_idx) {
  if (!video_ctx || !video_ctx->chunks || chunk_idx >= (size_t)video_ctx->chunk_count) {
    return -1;
  }

  xqc_chunk_t* chunk = video_ctx->chunks[chunk_idx];
  if (!chunk) return -1;

  xqc_chunk_state_t state =
      atomic_load_explicit(&chunk->state, memory_order_acquire);

  if (state == XQC_CHUNK_DOWNLOADED) {
    return 0;
  }

  if (state != XQC_CHUNK_INFLIGHT && state != XQC_CHUNK_INIT_FINISH) {
    return 0;
  }

  if (!chunk->chunk_info) {
    if (chunk->recv_size < MIN_MOOF_DATA
        && (chunk->request_size == 0 || chunk->recv_size < chunk->request_size))
    {
      return 0;
    }

    double dur_time = video_ctx->player ? video_ctx->player->duration : 0.0;
    if (xqc_video_chunk_init(video_ctx, chunk, chunk->data.data,
        chunk->recv_size, &dur_time) < 0) {
      if (chunk->request_size == 0 || chunk->recv_size < chunk->request_size) {
        return 0;
      }
      LOGE("Video", "Chunk %lu init failed!", chunk_idx);
      return -1;
    }
    if (video_ctx->player && chunk_idx == 0
        && dur_time > 1e-9 && isfinite(dur_time)) {
      video_ctx->player->duration = dur_time;
    }
  }

  xqc_chunk_info_t* chunk_info = chunk->chunk_info;
  if (!chunk_info || chunk_info->frame_count == 0) {
    if (chunk->request_size > 0 && chunk->recv_size >= chunk->request_size) {
      atomic_store_explicit(&chunk->state, XQC_CHUNK_DOWNLOADED,
                            memory_order_release);
    }
    return 0;
  }

  if (chunk->next_frame_idx == 0 && chunk->next_frame_thr == 0) {
    chunk->next_frame_thr = chunk_info->data_offset
                            + chunk_info->frames[0].bytes;
  }

  while (chunk->next_frame_idx < chunk_info->frame_count
         && chunk->recv_size >= chunk->next_frame_thr)
  {
    double frame_dur = chunk_info->frames[chunk->next_frame_idx].dur;
    chunk_info->buffered_time += frame_dur;

    chunk->next_frame_idx++;

    if (!atomic_load_explicit(&chunk->first_frame_ready,
                              memory_order_acquire)) {
      atomic_store_explicit(&chunk->first_frame_ready, 1,
                            memory_order_release);
    }

    if (chunk->next_frame_idx < chunk_info->frame_count) {
      chunk->next_frame_thr += chunk_info->frames[chunk->next_frame_idx].bytes;
    }
  }

  (void)xqc_video_refresh_buffered_time(video_ctx, chunk_info->duration);
  if (chunk->request_size > 0 && chunk->recv_size >= chunk->request_size
      && chunk->next_frame_idx == chunk_info->frame_count)
  {
    atomic_store_explicit(&chunk->state, XQC_CHUNK_DOWNLOADED,
                          memory_order_release);
  }

  return 0;
}

xqc_chunk_state_t
xqc_video_get_chunk_state(const xqc_video_ctx_t *video_ctx, int chunk_idx)
{
  if (!video_ctx || chunk_idx < 0 || chunk_idx >= video_ctx->chunk_count) {
    return XQC_CHUNK_PENDING;
  }

  if (video_ctx->chunks && video_ctx->chunks[chunk_idx]) {
    return atomic_load_explicit(&video_ctx->chunks[chunk_idx]->state,
                                memory_order_acquire);
  }

  if (video_ctx->consumed_index >= 0 && chunk_idx <= video_ctx->consumed_index) {
    return XQC_CHUNK_DOWNLOADED;
  }

  return XQC_CHUNK_PENDING;
}

int
xqc_chunk_state_is_inflight(xqc_chunk_state_t state)
{
  return state == XQC_CHUNK_INFLIGHT || state == XQC_CHUNK_INIT_FINISH;
}

int
xqc_chunk_state_is_playable(xqc_chunk_state_t state)
{
  return state == XQC_CHUNK_INIT_FINISH || state == XQC_CHUNK_DOWNLOADED;
}

int
xqc_chunk_state_is_downloaded(xqc_chunk_state_t state)
{
  return state == XQC_CHUNK_DOWNLOADED;
}

int
xqc_video_update_first_frame_ready(xqc_video_ctx_t *video_ctx, int chunk_idx)
{
  if (!video_ctx || !video_ctx->chunks
      || chunk_idx < 0 || chunk_idx >= video_ctx->chunk_count) {
    return 0;
  }

  xqc_chunk_t *chunk = video_ctx->chunks[chunk_idx];
  if (!chunk) return 0;

  (void)xqc_video_update(video_ctx, (size_t)chunk_idx);
  return atomic_load_explicit(&chunk->first_frame_ready,
                              memory_order_acquire);
}

int
xqc_video_chunk_first_frame_ready(const xqc_video_ctx_t *video_ctx,
                                  int chunk_idx)
{
  if (!video_ctx || !video_ctx->chunks
      || chunk_idx < 0 || chunk_idx >= video_ctx->chunk_count) {
    return 0;
  }

  xqc_chunk_t *chunk = video_ctx->chunks[chunk_idx];
  if (!chunk) return 0;

  if (xqc_chunk_state_is_downloaded(
          xqc_video_get_chunk_state(video_ctx, chunk_idx))) {
    return 1;
  }

  return atomic_load_explicit(&chunk->first_frame_ready,
                              memory_order_acquire);
}

int
xqc_video_next_pending_chunk_index(const xqc_video_ctx_t *video_ctx)
{
  if (!video_ctx) return -1;

  int first = video_ctx->consumed_index + 1;
  if (first < 0) first = 0;
  if (first > video_ctx->chunk_count) first = video_ctx->chunk_count;
  for (int i = first; i < video_ctx->chunk_count; ++i) {
    if (xqc_video_get_chunk_state(video_ctx, i) == XQC_CHUNK_PENDING) {
      return i;
    }
  }

  return video_ctx->chunk_count;
}

int
xqc_video_get_inflight_chunk_index(const xqc_video_ctx_t *video_ctx)
{
  if (!video_ctx) return -1;

  for (int i = 0; i < video_ctx->chunk_count; ++i) {
    if (xqc_chunk_state_is_inflight(
            xqc_video_get_chunk_state(video_ctx, i)))
    {
      return i;
    }
  }

  return -1;
}

void xqc_video_clone(const xqc_video_ctx_t *src, xqc_video_ctx_t *dst) {
  if (!src || !dst) return;

  /* 清理 dst */
  xqc_video_chunks_free(dst);

  if (dst->bitrates) {
    free(dst->bitrates);
    dst->bitrates = NULL;
  }
  if (dst->switch_model) {
    xqc_switch_model_destroy(dst->switch_model);
    dst->switch_model = NULL;
  }
  if (dst->smdp_switch_model) {
    xqc_switch_model_destroy(dst->smdp_switch_model);
    dst->smdp_switch_model = NULL;
  }

  /* 显式拷贝字段（避免 memcpy 复制出一堆共享指针） */
  dst->player         = src->player;

  dst->video_ts       = src->video_ts;
  dst->played_ts      = src->played_ts;
  dst->buffered_time  = src->buffered_time;
  dst->played_time    = src->played_time;

  dst->consumed_index = src->consumed_index;
  dst->trans_index    = src->trans_index;

  dst->rep_init_size  = src->rep_init_size;
  dst->rep_count      = src->rep_count;
  dst->chunk_count    = src->chunk_count;
  memcpy(dst->rep_bitrates_kbps, src->rep_bitrates_kbps,
         sizeof(dst->rep_bitrates_kbps));

  dst->state          = src->state;
  dst->last_rep_index = src->last_rep_index;
  dst->stats          = src->stats;

  /* chunks：只分配数组，不拷贝每个 chunk */
  dst->chunks = NULL;
  if (dst->chunk_count > 0) {
    dst->chunks = (xqc_chunk_t **)calloc((size_t)dst->chunk_count, sizeof(xqc_chunk_t *));
  }

  /* bitrates：按 chunk_count 分配（关键修复点） */
  dst->bitrates = NULL;
  if (src->bitrates && dst->chunk_count > 0) {
    dst->bitrates = (int *)malloc(sizeof(int) * (size_t)dst->chunk_count);
    if (dst->bitrates) {
      memcpy(dst->bitrates, src->bitrates, sizeof(int) * (size_t)dst->chunk_count);
    }
  }

  /* switch_model：按你的要求不拷贝 */
  dst->switch_model = NULL;
  dst->smdp_switch_model = NULL;
}

void xqc_video_chunks_free(xqc_video_ctx_t *video_ctx) {
  if (!video_ctx->chunks) return;

  for (int i = 0; i < video_ctx->chunk_count; ++i) {
    if (video_ctx->chunks[i]) {
      xqc_video_chunk_free(video_ctx, i);
    }
  }

  free(video_ctx->chunks);
  video_ctx->chunks = NULL;
}

void xqc_video_free(xqc_video_ctx_t *video_ctx) {
  if (!video_ctx) return;

  xqc_video_chunks_free(video_ctx);

  if (video_ctx->bitrates)
    free(video_ctx->bitrates);

  if (video_ctx->switch_model)
    xqc_switch_model_destroy(video_ctx->switch_model);

  if (video_ctx->smdp_switch_model)
    xqc_switch_model_destroy(video_ctx->smdp_switch_model);

  free(video_ctx);
}

bool xqc_video_should_switch(const xqc_video_ctx_t *video_ctx, double t_video) {
  if (!video_ctx || !video_ctx->switch_model) return 0;
  return xqc_switch_model_should_switch(video_ctx->switch_model, t_video);
}
