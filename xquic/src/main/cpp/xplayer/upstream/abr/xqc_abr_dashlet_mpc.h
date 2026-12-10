#ifndef XQC_ABR_DASHLET_MPC_H
#define XQC_ABR_DASHLET_MPC_H

#include "xplayer_types.h"

/* MPC ABR：按 request_queue 顺序枚举 horizon 内码率序列并写回队列。 */
int xqc_abr_select_mpc(xqc_player_ctx_t *player);

#endif /* XQC_ABR_DASHLET_MPC_H */
