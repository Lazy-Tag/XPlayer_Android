#include "xqc_mp4_box.h"

#include <inttypes.h>

int read_hdr(const uint8_t *b, size_t len, uint64_t *box_sz, size_t *hdr_sz) {
  if (len < 8)
    return 0;
  uint32_t s32 = xqc_be32(b);
  if (s32 == 0)
    return 0; /* 不支持到文件尾 */
  if (s32 == 1) {
    if (len < 16)
      return 0;
    *box_sz = xqc_be64(b + 8);
    *hdr_sz = 16;
  } else {
    *box_sz = s32;
    *hdr_sz = 8;
  }
  return *box_sz >= *hdr_sz && *box_sz <= len;
}

int is_container(const char *tp) {
  static const char *list[] = {"moov", "trak", "mdia", "minf", "stbl",
                               "dinf", "mvex", "moof", "traf", "mfra",
                               "meta", "udta", NULL};
  for (const char **p = list; *p; ++p)
    if (!memcmp(tp, *p, 4))
      return 1;
  return 0;
}

xqc_box_t *new_box(const char *tp, uint64_t size, const uint8_t *payload,
                   size_t ps) {
  xqc_box_t *b = calloc(1, sizeof(*b));
  memcpy(b->type, tp, 4);
  b->type[4] = '\0';
  b->size = size;
  b->payload = payload;
  b->payload_size = ps;
  return b;
}

/* ---------- 递归解析子盒子 ---------- */
int parse_children(xqc_box_t *p) {
  if (!is_container(p->type))
    return 1;
  const uint8_t *buf = p->payload;
  size_t len = p->payload_size;
  size_t o = 0, cnt = 0;
  while (o + 8 <= len) {
    uint64_t s;
    size_t h;
    if (!read_hdr(buf + o, len - o, &s, &h))
      break;
    ++cnt;
    o += s;
  }
  if (!cnt)
    return 1;
  p->children = calloc(cnt, sizeof(xqc_box_t *));
  p->child_count = cnt;

  o = 0;
  size_t idx = 0;
  while (o + 8 <= len && idx < cnt) {
    uint64_t s;
    size_t h;
    if (!read_hdr(buf + o, len - o, &s, &h))
      break;
    const char *tp = (const char *)(buf + o + 4);
    xqc_box_t *c = new_box(tp, s, buf + o + h, (size_t)s - h);
    p->children[idx++] = c;
    if (!parse_children(c))
      return 0;
    o += s;
  }
  return 1;
}

int xqc_box_parse_init(const uint8_t *buf, size_t len, xqc_box_t ***roots,
                       size_t *root_cnt) {
  /* 找 ftyp */
  size_t o = 0;
  uint64_t s;
  size_t h;
  if (!read_hdr(buf, len, &s, &h) || memcmp(buf + 4, "ftyp", 4))
    return 0;
  size_t off_ftyp = o, sz_ftyp = (size_t)s;
  o += s;

  /* 找 moov（紧跟其后或中间有 free） */
  while (o + 8 <= len) {
    if (!read_hdr(buf + o, len - o, &s, &h))
      return 0;
    if (!memcmp(buf + o + 4, "moov", 4))
      break;
    o += s;
  }
  if (o + 8 > len)
    return 0;
  size_t off_moov = o, sz_moov = (size_t)s;

  *root_cnt = 2;
  *roots = calloc(2, sizeof(xqc_box_t *));

  (*roots)[0] =
      new_box("ftyp", sz_ftyp,
              buf + off_ftyp + ((xqc_be32(buf + off_ftyp) == 1) ? 16 : 8),
              sz_ftyp - ((xqc_be32(buf + off_ftyp) == 1) ? 16 : 8));

  (*roots)[1] =
      new_box("moov", sz_moov,
              buf + off_moov + ((xqc_be32(buf + off_moov) == 1) ? 16 : 8),
              sz_moov - ((xqc_be32(buf + off_moov) == 1) ? 16 : 8));
  return parse_children((*roots)[1]);
}

xqc_box_t *xqc_box_child(xqc_box_t *p, const char *tp) {
  if (!p || !p->children)
    return NULL;
  for (size_t i = 0; i < p->child_count; i++)
    if (!memcmp(p->children[i]->type, tp, 4))
      return p->children[i];
  return NULL;
}
xqc_box_t *xqc_box_path(xqc_box_t *s, const char **path, int d) {
  for (int i = 0; i < d && s; i++)
    s = xqc_box_child(s, path[i]);
  return s;
}

void free_rec(xqc_box_t *b) {
  if (!b)
    return;
  for (size_t i = 0; i < b->child_count; i++)
    free_rec(b->children[i]);
  free(b->children);
  free(b);
}

void dump_tree(xqc_box_t *b, int indent) {
  for (int i = 0; i < indent; i++)
    putchar(' ');
  printf("Box %-4s size=%" PRIu64 " children=%zu\n", b->type, b->size,
         b->child_count);
  for (size_t i = 0; i < b->child_count; i++)
    dump_tree(b->children[i], indent + 2);
}

void xqc_box_free(xqc_box_t **roots, size_t cnt) {
  for (size_t i = 0; i < cnt; i++)
    free_rec(roots[i]);
  free(roots);
}
