#ifndef XQC_ABR_AMPHI_H
#define XQC_ABR_AMPHI_H

#include "xplayer_types.h"

struct xqc_smdp_state_s;

int xqc_abr_select_amphi(xqc_player_ctx_t *player);
int xqc_abr_amphi_select_rep_smdp(const xqc_player_ctx_t *player,
                                  const struct xqc_smdp_state_s *s,
                                  int slot,
                                  int video_index,
                                  int chunk_index,
                                  const double *B_slot_bps,
                                  double B_total_bps);

#endif /* XQC_ABR_AMPHI_H */
