#ifndef XQC_MPD_H
#define XQC_MPD_H

#define BASE_URL_LEN 128
#define RANGE_LEN    64

#include <stddef.h>
#include <stdint.h>

#include "xqc_video_buffer.h"

struct xqc_box_s;
typedef struct xqc_box_s xqc_box_t;

typedef struct xqc_video_range_s {
  char  **chunks;
  /* SIDX presentation timeline in microseconds. start is rounded down and
   * end is rounded up, so a consumer never omits media at a fractional tick
   * boundary when matching another track's interval. */
  uint64_t *start_time_us;
  uint64_t *end_time_us;
  size_t  cur_req;
  size_t  count;
} xqc_video_range_t;

/* representation */
typedef struct xqc_mpd_representation_s {
  char id[RANGE_LEN];
  long bandwidth;
  char codecs[RANGE_LEN];
  char mime_type[RANGE_LEN];
  char sar[RANGE_LEN];
  int  width;
  int  height;
  double frame_rate;

  char base_url[BASE_URL_LEN];

  char index_chunk[RANGE_LEN]; // SegmentBase
  int  timescale;              // SegmentBase
  char init_chunk[RANGE_LEN];  // Initialization

  xqc_player_buffer_t init_buffer;
  xqc_box_t          **mp4_box_roots;
  size_t               mp4_box_root_count;
  xqc_video_range_t    ranges;
} xqc_mpd_representation_t;

/* AdaptationSet */
typedef struct xqc_mpd_adaptation_set_s {
  char id[32];
  int  representation_count;
  xqc_mpd_representation_t *representations;
} xqc_mpd_adaptation_set_t;

/* Period */
typedef struct xqc_mpd_period_s {
  char id[32];
  int  adaptation_set_count;
  xqc_mpd_adaptation_set_t *adaptation_sets;
} xqc_mpd_period_t;

typedef struct xqc_mpd_ctx_s {
  char media_presentation_duration[32];
  int  period_count;
  xqc_mpd_period_t *periods;
} xqc_mpd_ctx_t;

/*
 * Android normally supplies the pinned native libxml2 build.  Embedders that
 * cannot package libxml2 may install an equivalent parser before creating any
 * player sessions.  Parser and disposer are installed or cleared as a pair.
 */
typedef xqc_mpd_ctx_t *(*xqc_mpd_parse_adapter_pt)(uint8_t *content,
                                                    size_t content_len);
typedef void (*xqc_mpd_free_adapter_pt)(xqc_mpd_ctx_t *mpd);

int xqc_mpd_set_parser_adapter(xqc_mpd_parse_adapter_pt parse_adapter,
                               xqc_mpd_free_adapter_pt free_adapter);

xqc_mpd_ctx_t *parse_mpd(uint8_t *content, size_t content_len);
void           free_mpd(xqc_mpd_ctx_t *mpd);
xqc_mpd_adaptation_set_t *xqc_mpd_video_adaptation_set(xqc_mpd_ctx_t *mpd);
const xqc_mpd_adaptation_set_t *xqc_mpd_video_adaptation_set_const(
    const xqc_mpd_ctx_t *mpd);
xqc_mpd_adaptation_set_t *xqc_mpd_audio_adaptation_set(xqc_mpd_ctx_t *mpd);
const xqc_mpd_adaptation_set_t *xqc_mpd_audio_adaptation_set_const(
    const xqc_mpd_ctx_t *mpd);

#endif /* XQC_MPD_H */
