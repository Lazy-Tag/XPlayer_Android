#ifndef XQC_ARGS_H
#define XQC_ARGS_H

#include <stdint.h>
#include <unistd.h>
#include <netinet/in.h>
#include <netdb.h>
#include <stdlib.h>

#include "xplayer_util.h"
#include "xqc_smdp_config.h"

#define MAX_PATH_CNT 2
#define RANGE_LEN 64

#define FILE_PATH       256
#define MAX_REQUEST_CNT 20480 /* client might deal MAX_REQUEST_CNT requests once */
#define MAX_REQUEST_LEN 256   /* the max length of a request */
#define g_host ""

typedef enum xqc_request_type_s {
    MPD_FILE,
    VIDEO_INIT,
    VIDEO_CHUNK,
    AUDIO_INIT,
    AUDIO_CHUNK,
} xqc_request_type_t;

typedef enum xqc_player_task_mode_s {
    MODE_SCMR,
    MODE_SCSR_SERIAL,
    MODE_SCSR_CONCURRENT,
} xqc_player_task_mode_t;

typedef struct xqc_player_request_s {
    char path[RESOURCE_LEN];
    char scheme[8];
    REQUEST_METHOD method;
    char auth[AUTHORITY_LEN];
    char url[URL_LEN];
    char range[RANGE_LEN];
    xqc_request_type_t req_type;
    char req_priority[RANGE_LEN];

    int video_index;
    int chunk_index;
    int rep_index;
} xqc_player_request_t;

typedef struct xqc_player_requests_s {
    int request_cnt;
    xqc_player_request_t reqs[MAX_REQUEST_CNT];
} xqc_player_requests_t;

/* network arguments */
typedef struct xqc_player_net_config_s {

  /* server addr info */
  struct sockaddr_in6 addr;
  int   addr_len;
  char  server_addr[64];
  short server_port;
  char  host[256];

  int   ipv6;
  CC_TYPE cc;      /* congestion control algorithm */
  int   pacing;    /* is pacing on */

  int   conn_timeout;

  xqc_player_task_mode_t mode;

  char iflist[MAX_PATH_CNT][128]; /* list of interfaces */
  int  ifcnt;

  char base_url[URL_LEN];

  uint8_t rebind_p0;
  uint8_t rebind_p1;

} xqc_player_net_config_t;

typedef struct xqc_player_http_header_s {
  const char *name;
  const char *value;
} xqc_player_http_header_t;

/* definition for quic */
#define MAX_SESSION_TICKET_LEN 8192   /* session ticket len */
#define MAX_TRANSPORT_PARAMS_LEN 8192 /* transport parameter len */
#define XQC_TOKEN_LEN 8192

#define SESSION_TICKET_FILE "session_ticket"
#define TRANSPORT_PARAMS_FILE "transport_params"
#define TOKEN_FILE "token"

typedef enum xqc_player_alpn_type_s {
    ALPN_HQ,
    ALPN_H3,
} xqc_player_alpn_type_t;

typedef struct xqc_player_quic_config_s {
  xqc_player_alpn_type_t alpn_type;
  char          alpn[16];

  int           st_len;
  char          st[MAX_SESSION_TICKET_LEN];
  int           tp_len;
  char          tp[MAX_TRANSPORT_PARAMS_LEN];
  int           token_len;
  char          token[XQC_TOKEN_LEN];

  uint64_t      keyupdate_pkt_threshold;

  uint8_t       mp_ack_on_any_path;

  int           mp_tack;
  int           mp_ack_schedule;
  int           qoe_ack_minrtt_schedule;
  int           mp_scheduler_t;

  char          mp_sched[32];

  uint32_t      reinjection;
  uint32_t      mp_recv_window;

  uint8_t       mp_version;
  uint64_t      init_max_path_id;

  int           is_interop_mode;

  uint8_t       send_path_standby;
  xqc_msec_t    path_status_timer_threshold;

  uint64_t      least_available_cid_count;

  uint64_t      idle_timeout;
  uint8_t       remove_path_flag;

  size_t        max_pkt_sz;

  int           multipath;
  double        mp_ack_k;
} xqc_player_quic_config_t;

/* environment config */
#define LOG_PATH "clog.log"
#define KEY_PATH "ckeys.log"
#define OUT_DIR  "."

typedef struct xqc_player_env_config_s {
  char log_path[256];
  int  log_level;

  char out_file_dir[256];

  char key_out_path[256];
} xqc_player_env_config_t;

/* video bundle args */
typedef struct xqc_player_video_cfg_s {
    int rand_seed;
    int enable_user_ops;
    int lambda;
    double uniform_sample;

    int enable_smdp_allocation;
    char switch_models_path[FILE_PATH];
    char global_switch_models_path[FILE_PATH];
    int smdp_horizon;
    int smdp_k;
    int download_video_count;
    xqc_abr_select_pt abr_select;
    xqc_preload_select_pt preload_select;
    int abr_cli_override;
    double amphi_min_play_prob;
    char abr_decision_trace_path[FILE_PATH];
    char gamora_socket_path[FILE_PATH];
    char gamora_model_path[FILE_PATH];
} xqc_player_video_cfg_t;

/* client args */
typedef struct xqc_player_client_args_s {
    xqc_player_net_config_t  net_cfg;
    xqc_player_quic_config_t quic_cfg;
    xqc_player_env_config_t  env_cfg;
    xqc_player_requests_t    req_cfg;
    xqc_player_video_cfg_t   video_cfg;
    const xqc_player_http_header_t *source_headers[VIDEO_SIZE];
    size_t source_header_counts[VIDEO_SIZE];
    const char *source_urls[VIDEO_SIZE];
    const char *source_base_urls[VIDEO_SIZE];
    size_t source_count;
} xqc_player_client_args_t;

void xqc_player_init_args(xqc_player_client_args_t *args);

void xqc_player_parse_args(int argc, char *argv[],
                           xqc_player_client_args_t *args);

#endif /* XQC_ARGS_H */
