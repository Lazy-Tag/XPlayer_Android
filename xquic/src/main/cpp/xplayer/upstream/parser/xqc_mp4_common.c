#include "xqc_mp4_common.h"

uint32_t xqc_be32(const uint8_t *p) {
  return (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

uint64_t xqc_be64(const uint8_t *p) {
  return ((uint64_t)xqc_be32(p) << 32) | xqc_be32(p + 4);
}
