#ifndef XQC_SMDP_COMMON_H
#define XQC_SMDP_COMMON_H

#include "xplayer_util.h"
#include "xqc_smdp_config.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include <stdint.h>
#include <stdatomic.h>

/* ========================= small hash helpers ========================= */
static inline uint64_t
xqc_hash_mix_u64(uint64_t h, uint64_t x)
{
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    x = x ^ (x >> 31);
    h ^= x + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

static inline int32_t
xqc_q_s(double v, double step)
{
    if (!isfinite(v)) return 0;
    if (step <= 1e-12) step = 1e-3;
    return (int32_t)llround(v / step);
}

static inline int64_t
xqc_q_bits(double v_bits, double step_bits)
{
    if (!isfinite(v_bits)) return 0;
    if (step_bits <= 1.0) step_bits = 1.0;
    return (int64_t)llround(v_bits / step_bits);
}

static inline int64_t
xqc_q_bps(double bps, double step_bps)
{
    if (!isfinite(bps)) return 0;
    if (step_bps <= 1.0) step_bps = 1.0;
    return (int64_t)llround(bps / step_bps);
}

static inline double
xqc_linspace_point(double lo, double hi, int i, int n)
{
    if (n <= 0) return lo;
    if (i <= 0) return lo;
    if (i >= n) return hi;
    return lo + (hi - lo) * ((double)i / (double)n);
}

#endif /* XQC_SMDP_COMMON_H */
