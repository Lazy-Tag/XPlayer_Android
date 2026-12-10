#include "xqc_smdp_candidate.h"

#include <stdint.h>

static double
xqc_frac_clamp(double x)
{
    if (!isfinite(x) || x < 0.0) return 0.0;
    if (x > 1.0) return 1.0;
    return x;
}

static int
xqc_smdp_active_slots(const xqc_smdp_state_t *s, int slots[XQC_FIXED_K])
{
    if (!s || !slots) return 0;

    int k = xqc_smdp_clamp_k(s->k);
    int n = 0;
    for (int i = 0; i < k && n < XQC_FIXED_K; ++i) {
        if (!s->a[i].valid) continue;
        slots[n++] = i;
    }
    return n;
}

static uint64_t
xqc_simplex_grid_count_limited(int units, int streams, uint64_t limit)
{
    if (units < 0 || streams <= 0) return 0;
    if (streams == 1) return 1;

    int n = units + streams - 1;
    int k = streams - 1;
    if (k > n - k) k = n - k;

    long double count = 1.0;
    for (int i = 1; i <= k; ++i) {
        count *= (long double)(n - k + i);
        count /= (long double)i;
        if (count > (long double)limit) return limit + 1;
    }

    if (count < 0.0) return limit + 1;
    return (uint64_t)(count + 0.5L);
}

static int
xqc_root_grid_units(int streams)
{
    if (streams <= 1) return 1;

    uint64_t limit = XQC_SMDP_ROOT_MAX_CANDIDATES;
    if (limit < 1) limit = 1;

    int best = 0;
    for (int units = 1; units < 1000000; ++units) {
        uint64_t cnt = xqc_simplex_grid_count_limited(units, streams, limit);
        if (cnt > limit) break;
        best = units;
    }

    return best;
}

static void
xqc_emit_units(const int slots[XQC_FIXED_K], int nslots,
               const int units[XQC_FIXED_K], int total_units,
               double B_total_bps,
               xqc_smdp_candidate_cb cb, void *user_data,
               int *count)
{
    if (!cb || nslots <= 0) return;
    if (!isfinite(B_total_bps) || B_total_bps < 0.0) B_total_bps = 0.0;

    double action[XQC_FIXED_K] = {0.0};

    if (total_units <= 0) {
        double share = B_total_bps / (double)nslots;
        for (int i = 0; i < nslots; ++i) {
            action[slots[i]] = share;
        }
    } else {
        for (int i = 0; i < nslots; ++i) {
            int u = units ? units[i] : 0;
            if (u < 0) u = 0;
            action[slots[i]] = B_total_bps * ((double)u / (double)total_units);
        }
    }

    cb(user_data, action);
    if (count) (*count)++;
}

static void
xqc_enumerate_root_rec(const int slots[XQC_FIXED_K], int nslots,
                       int pos, int remaining_units,
                       int total_units, int units[XQC_FIXED_K],
                       double B_total_bps,
                       xqc_smdp_candidate_cb cb, void *user_data,
                       int *count)
{
    if (pos == nslots - 1) {
        units[pos] = remaining_units;
        xqc_emit_units(slots, nslots, units, total_units,
                       B_total_bps, cb, user_data, count);
        return;
    }

    for (int u = 0; u <= remaining_units; ++u) {
        units[pos] = u;
        xqc_enumerate_root_rec(slots, nslots, pos + 1,
                               remaining_units - u,
                               total_units, units,
                               B_total_bps, cb, user_data, count);
    }
}

static int
xqc_generate_root_candidates(const int slots[XQC_FIXED_K], int nslots,
                             double B_total_bps,
                             xqc_smdp_candidate_cb cb, void *user_data)
{
    int units = xqc_root_grid_units(nslots);
    int count = 0;

    if (units <= 0) {
        xqc_emit_units(slots, nslots, NULL, 0,
                       B_total_bps, cb, user_data, &count);
        return count;
    }

    int cur[XQC_FIXED_K] = {0};
    xqc_enumerate_root_rec(slots, nslots, 0, units, units, cur,
                           B_total_bps, cb, user_data, &count);
    return count;
}

static void
xqc_anchor_to_units(const int slots[XQC_FIXED_K], int nslots,
                    double B_total_bps,
                    const double anchor_B[XQC_FIXED_K],
                    int total_units,
                    int out_units[XQC_FIXED_K])
{
    for (int i = 0; i < XQC_FIXED_K; ++i) out_units[i] = 0;
    if (nslots <= 0 || total_units <= 0) return;

    double denom = 0.0;
    if (anchor_B) {
        for (int i = 0; i < nslots; ++i) {
            double b = anchor_B[slots[i]];
            if (isfinite(b) && b > 0.0) denom += b;
        }
    }
    int has_anchor = denom > XQC_EPS;
    if (!has_anchor) denom = B_total_bps;

    double rem[XQC_FIXED_K] = {0.0};
    int used = 0;

    for (int i = 0; i < nslots; ++i) {
        double frac = (has_anchor && denom > XQC_EPS)
                    ? xqc_frac_clamp(anchor_B[slots[i]] / denom)
                    : (1.0 / (double)nslots);
        double exact = frac * (double)total_units;
        int u = (int)floor(exact);
        if (u < 0) u = 0;
        if (u > total_units) u = total_units;
        out_units[i] = u;
        rem[i] = exact - (double)u;
        used += u;
    }

    while (used < total_units) {
        int best = 0;
        for (int i = 1; i < nslots; ++i) {
            if (rem[i] > rem[best]) best = i;
        }
        out_units[best]++;
        rem[best] = -1.0;
        used++;
    }

    while (used > total_units) {
        int best = -1;
        for (int i = 0; i < nslots; ++i) {
            if (out_units[i] <= 0) continue;
            if (best < 0 || rem[i] < rem[best]) best = i;
        }
        if (best < 0) break;
        out_units[best]--;
        used--;
    }
}

static int
xqc_generate_neighbor_candidates(const int slots[XQC_FIXED_K], int nslots,
                                 double B_total_bps,
                                 const double anchor_B[XQC_FIXED_K],
                                 xqc_smdp_candidate_cb cb, void *user_data)
{
    int total_units = xqc_root_grid_units(nslots);
    int count = 0;

    int anchor_units[XQC_FIXED_K] = {0};
    xqc_anchor_to_units(slots, nslots, B_total_bps, anchor_B,
                        total_units, anchor_units);

    xqc_emit_units(slots, nslots, anchor_units, total_units,
                   B_total_bps, cb, user_data, &count);

    if (total_units <= 0) return count;

    for (int from = 0; from < nslots; ++from) {
        if (anchor_units[from] <= 0) continue;

        for (int to = 0; to < nslots; ++to) {
            if (to == from) continue;

            int cand[XQC_FIXED_K];
            memcpy(cand, anchor_units, sizeof(cand));
            cand[from]--;
            cand[to]++;

            xqc_emit_units(slots, nslots, cand, total_units,
                           B_total_bps, cb, user_data, &count);
        }
    }

    return count;
}

int
xqc_smdp_generate_candidates(const xqc_smdp_state_t *s,
                             double B_total_bps,
                             const double anchor_B[XQC_FIXED_K],
                             xqc_smdp_candidate_cb cb,
                             void *user_data)
{
    if (!s || !cb) return 0;

    int slots[XQC_FIXED_K] = {0};
    int nslots = xqc_smdp_active_slots(s, slots);
    if (nslots <= 0) return 0;

    if (nslots == 1) {
        int units[XQC_FIXED_K] = {1};
        int count = 0;
        xqc_emit_units(slots, nslots, units, 1,
                       B_total_bps, cb, user_data, &count);
        return count;
    }

    if (!anchor_B) {
        return xqc_generate_root_candidates(slots, nslots,
                                            B_total_bps, cb, user_data);
    }

    return xqc_generate_neighbor_candidates(slots, nslots,
                                            B_total_bps, anchor_B,
                                            cb, user_data);
}
