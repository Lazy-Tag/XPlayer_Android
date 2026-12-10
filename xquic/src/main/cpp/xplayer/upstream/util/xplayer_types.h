#ifndef XPLAYER_TYPES_H
#define XPLAYER_TYPES_H

/* Shared context forward declarations. Keep this header dependency-free. */
struct xqc_player_ctx_s;
typedef struct xqc_player_ctx_s xqc_player_ctx_t;
typedef int (*xqc_abr_select_pt)(xqc_player_ctx_t *player);
typedef int (*xqc_preload_select_pt)(xqc_player_ctx_t *player);

struct xqc_video_ctx_s;
typedef struct xqc_video_ctx_s xqc_video_ctx_t;

struct xqc_abr_ctx_s;
typedef struct xqc_abr_ctx_s xqc_abr_ctx_t;

struct xqc_downloader_s;
typedef struct xqc_downloader_s xqc_downloader_t;

struct xqc_switch_model_s;
typedef struct xqc_switch_model_s xqc_switch_model_t;

struct xqc_mpd_ctx_s;
typedef struct xqc_mpd_ctx_s xqc_mpd_ctx_t;

struct xqc_mpd_representation_s;
typedef struct xqc_mpd_representation_s xqc_mpd_representation_t;

struct xqc_player_client_args_s;
typedef struct xqc_player_client_args_s xqc_player_client_args_t;

#endif /* XPLAYER_TYPES_H */
