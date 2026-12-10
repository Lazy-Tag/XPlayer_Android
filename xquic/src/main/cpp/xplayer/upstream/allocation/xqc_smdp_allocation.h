#ifndef XQC_ALLOCATION_H
#define XQC_ALLOCATION_H

#include "xplayer_types.h"

/**
 * SMDP/MPC allocator (active K is runtime-configured, capacity XQC_FIXED_K):
 *  - event-driven: only at current call time decide B split
 *  - lookahead HORIZON steps with Monte Carlo scenarios
 *
 * @param player         xplayer context
 * @param B_total_bps    total available bandwidth (bits per second)
 * @param out_Bi         per-video bandwidth allocation ratio, VIDEO_SIZE length
 * @param effective_delay_s
 *                       time before this allocation reaches the server
 * @return number of transmitting videos handled
 */
int xqc_player_allocate_bandwidth_smdp(xqc_player_ctx_t *player,
                                      double B_total_bps,
                                      double *out_Bi,
                                      int horizon,
                                      double effective_delay_s);

#endif
