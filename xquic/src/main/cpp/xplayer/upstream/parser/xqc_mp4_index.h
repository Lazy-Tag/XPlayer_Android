#ifndef XQC_MP4_INDEX_H
#define XQC_MP4_INDEX_H

#include "xqc_mp4_common.h"
#include "xqc_mpd.h"

int xqc_parse_index_chunk(uint64_t idx_end, const uint8_t *sidx_buf,
                          size_t sidx_size, xqc_video_range_t *out_ranges);

/* Returns the inclusive audio-reference span whose SIDX presentation
 * intervals overlap one video reference. */
int xqc_media_range_overlap_span(const xqc_video_range_t *video_ranges,
                                 size_t video_index,
                                 const xqc_video_range_t *audio_ranges,
                                 size_t *out_first_audio,
                                 size_t *out_last_audio);

#endif /* XQC_MP4_INDEX_H */
