// xqc_frag.c

#include "xqc_mp4_frag.h"
#include "xqc_mp4_box.h"

/* ---------- trex ---------- */
int xqc_parse_trex(xqc_box_t *moov, xqc_trex_t *out) {
  if (!moov || !out)
    return 0;

  const char *path[] = {"mvex", "trex"};
  xqc_box_t *trex = xqc_box_path(moov, path, 2);
  if (!trex || trex->payload_size < 24)
    return 0;

  const uint8_t *p = trex->payload;
  out->def_dur = xqc_be32(p + 12);
  out->def_size = xqc_be32(p + 16);
  out->def_flags = xqc_be32(p + 20);
  return 1;
}

/* --- 在 buf 中查找 type box --- */
static int find_box(const uint8_t *buf, size_t sz, const char *type,
                    size_t *off, size_t *bsz) {
  size_t o = 0;
  while (o + 8 <= sz) {
    uint32_t s32 = xqc_be32(buf + o);
    if (s32 == 1 && sz - o < 16)
      break;
    uint64_t size = s32 == 1 ? xqc_be64(buf + o + 8) : s32;
    size_t hdr = s32 == 1 ? 16 : 8;
    if (size < hdr || size > SIZE_MAX || (size_t)size > sz - o)
      break;
    if (!memcmp(buf + o + 4, type, 4)) {
      *off = o;
      *bsz = (size_t)size;
      return 1;
    }
    o += size;
  }
  return 0;
}

/* --- 在 container payload 中按 path 找到 payload --- */
static int find_box_path(const uint8_t *buf, size_t sz, const char *path[],
                         int depth, const uint8_t **out_p, size_t *out_sz) {
  const uint8_t *p = buf;
  size_t cursz = sz;
  for (int i = 0; i < depth; ++i) {
    size_t off, bsz;
    if (!find_box(p, cursz, path[i], &off, &bsz))
      return 0;
    uint32_t s32 = xqc_be32(p + off);
    size_t hdr = s32 == 1 ? 16 : 8;
    p = p + off + hdr;
    cursz = bsz - hdr;
  }
  *out_p = p;
  *out_sz = cursz;
  return 1;
}

typedef struct xqc_tfhd_defaults_s {
  int has_duration;
  int has_size;
  uint32_t duration;
  uint32_t size;
} xqc_tfhd_defaults_t;

static int
xqc_mp4_skip_field(size_t *offset, size_t width, size_t payload_size)
{
  if (!offset || *offset > payload_size || width > payload_size - *offset) {
    return 0;
  }
  *offset += width;
  return 1;
}

static int
xqc_mp4_read_u32(const uint8_t *payload, size_t payload_size,
                 size_t *offset, uint32_t *value)
{
  if (!payload || !value
      || !xqc_mp4_skip_field(offset, sizeof(uint32_t), payload_size)) {
    return 0;
  }
  *value = xqc_be32(payload + *offset - sizeof(uint32_t));
  return 1;
}

static int
xqc_parse_tfhd_defaults(const uint8_t *payload, size_t payload_size,
                        xqc_tfhd_defaults_t *defaults)
{
  if (!payload || !defaults || payload_size < 8) {
    return 0;
  }

  memset(defaults, 0, sizeof(*defaults));
  uint32_t flags =
      ((uint32_t)payload[1] << 16)
      | ((uint32_t)payload[2] << 8)
      | (uint32_t)payload[3];
  size_t offset = 8; /* full-box header + track_ID */

  if ((flags & 0x000001)
      && !xqc_mp4_skip_field(&offset, sizeof(uint64_t), payload_size)) {
    return 0;
  }
  if ((flags & 0x000002)
      && !xqc_mp4_skip_field(&offset, sizeof(uint32_t), payload_size)) {
    return 0;
  }
  if (flags & 0x000008) {
    if (!xqc_mp4_read_u32(payload, payload_size, &offset,
                          &defaults->duration)) {
      return 0;
    }
    defaults->has_duration = 1;
  }
  if (flags & 0x000010) {
    if (!xqc_mp4_read_u32(payload, payload_size, &offset, &defaults->size)) {
      return 0;
    }
    defaults->has_size = 1;
  }
  if ((flags & 0x000020)
      && !xqc_mp4_skip_field(&offset, sizeof(uint32_t), payload_size)) {
    return 0;
  }
  return 1;
}

xqc_chunk_info_t *xqc_mp4_get_chunk_info(xqc_box_t *moov,
                                         const uint8_t *chunk_buf,
                                         size_t chunk_len, size_t *moof_sz,
                                         double *dur_time) {
  if (!moov || !chunk_buf || !moof_sz) {
    return NULL;
  }

  /* 1. 从 moov box 读取 timescale */
  const char *mdhd_path[] = {"trak", "mdia", "mdhd"};
  xqc_box_t *mdhd = xqc_box_path(moov, mdhd_path, 3);
  if (!mdhd || mdhd->payload_size < 1) {
    return NULL;
  }
  uint8_t ver = mdhd->payload[0];
  size_t ts_off = ver ? 20 : 12;
  if (ts_off > mdhd->payload_size
      || sizeof(uint32_t) > mdhd->payload_size - ts_off) {
    return NULL;
  }
  uint32_t timescale = xqc_be32(mdhd->payload + ts_off);

  /* 2. 解析 trex 默认值 */
  xqc_trex_t trex;
  if (!xqc_parse_trex(moov, &trex)) {
    return NULL;
  }

  /* 3. 在本段数据里找 moof box */
  size_t moof_off;
  if (!find_box(chunk_buf, chunk_len, "moof", &moof_off, moof_sz)) {
    return NULL;
  }
  const uint8_t *moof_p = chunk_buf + moof_off;
  size_t hdr = (xqc_be32(moof_p) == 1 ? 16 : 8);
  const uint8_t *mf_payload = moof_p + hdr;
  size_t mf_psz = *moof_sz - hdr;

  /* 4. 解析 tfhd 默认值；优先级高于 trex */
  uint32_t default_duration = trex.def_dur;
  uint32_t default_size = trex.def_size;
  const char *path_tfhd[] = {"traf", "tfhd"};
  const uint8_t *tfhd_p;
  size_t tfhd_sz;
  if (find_box_path(mf_payload, mf_psz, path_tfhd, 2, &tfhd_p, &tfhd_sz)) {
    xqc_tfhd_defaults_t tfhd;
    if (!xqc_parse_tfhd_defaults(tfhd_p, tfhd_sz, &tfhd)) {
      return NULL;
    }
    if (tfhd.has_duration) {
      default_duration = tfhd.duration;
    }
    if (tfhd.has_size) {
      default_size = tfhd.size;
    }
  }

  /* 5. 在 moof payload 里找 trun */
  const char *path_trun[] = {"traf", "trun"};
  const uint8_t *trun_p;
  size_t trun_sz;
  if (!find_box_path(mf_payload, mf_psz, path_trun, 2, &trun_p, &trun_sz) ||
      trun_sz < 8) {
    return NULL;
  }

  /* 6. 解析 trun header */
  uint32_t flags = (trun_p[1] << 16) | (trun_p[2] << 8) | trun_p[3];
  uint32_t scnt = xqc_be32(trun_p + 4);
  size_t idx = 8;
  if ((flags & 0x000001)
      && !xqc_mp4_skip_field(&idx, sizeof(uint32_t), trun_sz)) {
    return NULL;
  }
  if ((flags & 0x000004)
      && !xqc_mp4_skip_field(&idx, sizeof(uint32_t), trun_sz)) {
    return NULL;
  }

  size_t sample_width = 0;
  if (flags & 0x000100) sample_width += sizeof(uint32_t);
  if (flags & 0x000200) sample_width += sizeof(uint32_t);
  if (flags & 0x000400) sample_width += sizeof(uint32_t);
  if (flags & 0x000800) sample_width += sizeof(uint32_t);
  if (sample_width > 0
      && (idx > trun_sz || scnt > (trun_sz - idx) / sample_width)) {
    return NULL;
  }

  /* 7. 分配并填充输出结构 */
  xqc_chunk_info_t *out = calloc(1, sizeof(xqc_chunk_info_t));
  if (!out) {
    return NULL;
  }
  out->buffered_time = 0.0;
  out->frame_count = scnt;
  out->data_offset = *moof_sz + 0x08;
  if (scnt > 0) {
    out->frames = calloc(scnt, sizeof(xqc_frame_info_t));
  }
  if (scnt > 0 && !out->frames) {
    free(out);
    return NULL;
  }

  double fallback_duration =
      (dur_time && *dur_time > 1e-9) ? *dur_time : 0.0;
  double fallback_frame_duration =
      (fallback_duration > 1e-9 && scnt > 0)
      ? fallback_duration / (double)scnt
      : 0.0;
  double t = 0.0;
  double total_duration = 0.0;
  for (uint32_t i = 0; i < scnt; ++i) {
    uint32_t dur = default_duration;
    uint32_t size = default_size;
    if ((flags & 0x000100)
        && !xqc_mp4_read_u32(trun_p, trun_sz, &idx, &dur)) {
      goto parse_error;
    }
    if ((flags & 0x000200)
        && !xqc_mp4_read_u32(trun_p, trun_sz, &idx, &size)) {
      goto parse_error;
    }
    if ((flags & 0x000400)
        && !xqc_mp4_skip_field(&idx, sizeof(uint32_t), trun_sz)) {
      goto parse_error;
    }
    if ((flags & 0x000800)
        && !xqc_mp4_skip_field(&idx, sizeof(uint32_t), trun_sz)) {
      goto parse_error;
    }

    double start = t;
    double dur_s = (timescale > 0) ? (double)dur / (double)timescale : 0.0;
    if (!(dur_s > 1e-9) && fallback_frame_duration > 1e-9) {
      dur_s = fallback_frame_duration;
    }
    double kbps = (dur_s > 1e-9) ? (size * 8.0 / dur_s) / 1000.0 : 0.0;

    out->frames[i].start = start;
    out->frames[i].dur = dur_s;
    out->frames[i].bytes = size;
    out->frames[i].kbps = kbps;

    total_duration += dur_s;

    t += dur_s;
  }

  out->duration = total_duration;
  if (dur_time) {
    *dur_time = total_duration;
  }
  if (out->frame_count > 0) {
    size_t first_bytes = out->frames[0].bytes;
    out->first_frame_end =
        (SIZE_MAX - out->data_offset >= first_bytes)
        ? out->data_offset + first_bytes
        : SIZE_MAX;
  } else {
    out->first_frame_end = out->data_offset;
  }

  return out;

parse_error:
  free(out->frames);
  free(out);
  return NULL;
}
