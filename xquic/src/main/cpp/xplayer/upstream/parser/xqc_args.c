#include "xqc_args.h"
#include "xqc_abr_amphi.h"
#include "xqc_abr_dashlet_online.h"
#include "xqc_abr_deload.h"
#include "xqc_abr_gamora.h"
#include "xqc_abr_dashlet_mpc.h"
#include "xqc_abr_oracle.h"
#include "xqc_abr_throughput.h"
#include "xqc_preload.h"
#include "xplayer_log.h"

#include <math.h>
#include <string.h>
#include <strings.h>

static void
xqc_player_set_preload_algo(xqc_player_video_cfg_t *cfg, const char *name)
{
  if (!cfg || !name) return;

  if (strcasecmp(name, "deload") == 0) {
    cfg->preload_select = xqc_preload_select_deload;
    cfg->enable_smdp_allocation = 0;
    if (!cfg->abr_cli_override) {
      cfg->abr_select = xqc_abr_select_deload;
    }
    return;
  }

  if (strcasecmp(name, "amphi") == 0) {
    cfg->preload_select = xqc_preload_select_amphi;
    cfg->enable_smdp_allocation = 1;
    if (!cfg->abr_cli_override) {
      cfg->abr_select = xqc_abr_select_amphi;
    }
    return;
  }

  if (strcasecmp(name, "oracle") == 0) {
    cfg->preload_select = xqc_preload_select_oracle;
    cfg->enable_smdp_allocation = 0;
    if (!cfg->abr_cli_override) {
      cfg->abr_select = xqc_abr_select_oracle_mpc;
    }
    return;
  }

  if (strcasecmp(name, "gamora") == 0) {
    cfg->preload_select = xqc_preload_select_gamora;
    cfg->enable_smdp_allocation = 0;
    if (!cfg->abr_cli_override) {
      cfg->abr_select = xqc_abr_select_gamora;
    }
    return;
  }

  if (strcasecmp(name, "dashlet") != 0) {
    LOGW("Args", "unknown preload algorithm '%s', fallback to dashlet", name);
  }
  cfg->preload_select = xqc_preload_select_dashlet;
  cfg->enable_smdp_allocation = 0;
  if (!cfg->abr_cli_override) {
    cfg->abr_select = xqc_abr_select_mpc;
  }
}

/* set client args to default values */
void xqc_player_init_args(xqc_player_client_args_t *args) {
  memset(args, 0, sizeof(xqc_player_client_args_t));

  /* net cfg */
  args->net_cfg.conn_timeout = 30;
  strncpy(args->net_cfg.server_addr, "127.0.0.1",
          sizeof(args->net_cfg.server_addr));
  args->net_cfg.server_port = 8443;

  /* env cfg */
  args->env_cfg.log_level = XQC_LOG_DEBUG;
  strncpy(args->env_cfg.log_path, LOG_PATH, sizeof(args->env_cfg.log_path));
  strncpy(args->env_cfg.out_file_dir, OUT_DIR,
          sizeof(args->env_cfg.out_file_dir));
  strncpy(args->env_cfg.key_out_path, KEY_PATH,
          sizeof(args->env_cfg.out_file_dir));

  /* quic cfg */
  args->quic_cfg.alpn_type = ALPN_H3;
  strncpy(args->quic_cfg.alpn, "h3", sizeof(args->quic_cfg.alpn));
  args->quic_cfg.keyupdate_pkt_threshold = UINT64_MAX;
  args->quic_cfg.mp_version = XQC_MULTIPATH_10;
  args->quic_cfg.init_max_path_id = 2;
  args->quic_cfg.max_pkt_sz = 1200;

  /* video cfg */
  args->video_cfg.rand_seed = 42;
  args->video_cfg.enable_user_ops = 0;
  args->video_cfg.smdp_horizon = 3;
  args->video_cfg.smdp_k = XQC_SMDP_DEFAULT_K;
  args->video_cfg.download_video_count = VIDEO_SIZE;
  args->video_cfg.lambda = 0;
  args->video_cfg.uniform_sample = 0.0;
  args->video_cfg.enable_smdp_allocation = 0;
  args->video_cfg.preload_select = xqc_preload_select_dashlet;
  args->video_cfg.abr_cli_override = 0;
  args->video_cfg.abr_select = xqc_abr_select_dashlet;
  args->video_cfg.amphi_min_play_prob = XQC_AMPHI_MIN_PLAY_PROB_DEFAULT;
}

void xqc_player_usage(int argc, char *argv[]) {
  char *prog = argv[0];
  char *const slash = strrchr(prog, '/');
  if (slash) {
    prog = slash + 1;
  }

  LOGI("Usage",
       "\n%s [Options]\n"
       "\n"
       "Options:\n"
       "   -a    Server addr.\n"
       "   -p    Server port.\n"
       "   -c    Congestion control. b:BBR B:BBRv2 c:CUBIC r:Reno P:Copa\n"
       "   -C    Enable pacing.\n"
       "   -D    Directory to save response bodies.\n"
       "   -l    Log level. e:error d:debug\n"
       "   -U    Request URL (addr/port parsed from URL).\n"
       "   -M    Enable multipath.\n"
       "   -o    Use interop mode.\n"
       "   -i    Interface for creating a path (repeatable, e.g., -i lo -i lo).\n"
       "   -P    Allow ACK_MP on any path.\n"
       "   -s    MP scheduler (interop|minrtt|backup), default: interop\n"
       "   -R    Reinjection mode (1|2|4).\n"
       "   -O    MP max receive window.\n"
       "   -F    MTU size (default: 1200).\n"
       "   -W    Enable TACK to reduce ACK frequency.\n"
       "   -X    Enable ACK scheduling.\n"
       "   -Y    Enable attach stream on a specific path.\n"
       "   -E    Switch-model RNG seed.\n"
       "   -e    Enable deterministic pause/back/seek/speed user operations.\n"
       "   -G    Switch-model directory path.\n"
       "   -g    Global switch-model directory for SMDP only, after switch-time sampling.\n"
       "   -k    Uniform switch-time sampling in [0, k) seconds (k=0 => empirical).\n"
       "   -L    Allocation lambda.\n"
       "   -I    redundantly send QoE update ACK_MP on both paths.\n"
       "   -K    ACK-scheduler parameter k (float).\n"
       "   -J    SMDP active concurrent video slots (1..5).\n"
       "   -H    SMDP horizon (lookahead steps, integer).\n"
       "   -B    Number of videos available for downloading; playback stays 10 videos.\n"
       "   -Q    Preload algorithm: dashlet|deload|oracle|amphi|gamora.\n"
       "   -A    Use throughput-based ABR.\n"
       "   -u    Amphi minimum play probability for new chunk requests.\n"
       "   -z    Replay ABR decisions from trace file.\n",
       prog);
}

void xqc_player_parse_args(int argc, char *argv[],
                           xqc_player_client_args_t *args) {
  int ch = 0;
  while ((ch = getopt(argc, argv,
                      "a:p:c:Ct:m:D:l:k:U:Moi:PWXYIes:N:R:V:F:ZO:E:G:g:L:K:J:H:AB:Q:u:z:")) != -1) {
    switch (ch) {
    case 'a':
      LOGD("Args", "server addr: %s", optarg);
      snprintf(args->net_cfg.server_addr, sizeof(args->net_cfg.server_addr),
               "%s", optarg);
      break;

    case 'p':
      LOGD("Args", "server port: %s", optarg);
      args->net_cfg.server_port = atoi(optarg);
      break;

    case 'c':
      LOGD("Args", "cc: %s", optarg);
      switch (*optarg) {
      case 'b':
        args->net_cfg.cc = CC_TYPE_BBR;
        break;
      case 'B':
        args->net_cfg.cc = CC_TYPE_BBR2;
        break;
      case 'c':
        args->net_cfg.cc = CC_TYPE_CUBIC;
        break;
      case 'r':
        args->net_cfg.cc = CC_TYPE_RENO;
        break;
      case 'P':
        args->net_cfg.cc = CC_TYPE_COPA;
        break;
      default:
        break;
      }
      break;

    case 'C':
      LOGD("Args", "pacing: on");
      args->net_cfg.pacing = 1;
      break;

    case 'm':
      LOGD("Args", "multi connection: %s", optarg);
      switch (atoi(optarg)) {
      case 0:
        args->net_cfg.mode = MODE_SCMR;
        break;
      case 1:
        args->net_cfg.mode = MODE_SCSR_SERIAL;
        break;
      case 2:
        args->net_cfg.mode = MODE_SCSR_CONCURRENT;
        break;
      default:
        break;
      }
      break;

    case 'D':
      LOGD("Args", "save body dir: %s", optarg);
      strncpy(args->env_cfg.out_file_dir, optarg,
              sizeof(args->env_cfg.out_file_dir) - 1);
      args->env_cfg.out_file_dir[sizeof(args->env_cfg.out_file_dir) - 1] = '\0';
      break;

    case 'l':
      LOGD("Args", "log level: %s", optarg);
      args->env_cfg.log_level = optarg[0];
      break;

    case 'U':
      LOGD("Args", "url: %s", optarg);
      strncpy(args->net_cfg.base_url, optarg, sizeof(args->net_cfg.base_url) - 1);
      args->net_cfg.base_url[sizeof(args->net_cfg.base_url) - 1] = '\0';
      break;

    case 'M':
      LOGD("Args", "multipath: on");
      args->quic_cfg.multipath = 1;
      break;

    case 'o':
      LOGD("Args", "interop mode: on");
      args->quic_cfg.is_interop_mode = 1;
      break;

    case 'i':
      LOGD("Args", "add interface: %s", optarg);
      if (args->net_cfg.ifcnt < MAX_PATH_CNT) {
        strncpy(args->net_cfg.iflist[args->net_cfg.ifcnt], optarg,
                sizeof(args->net_cfg.iflist[args->net_cfg.ifcnt]) - 1);
        args->net_cfg.iflist[args->net_cfg.ifcnt][sizeof(args->net_cfg.iflist[args->net_cfg.ifcnt]) - 1] = '\0';
        args->net_cfg.ifcnt++;
      } else {
        LOGD("Args", "too many interfaces (two at most)!");
        return;
      }
      break;

    case 'P':
      LOGD("Args", "ACK_MP any-path: on");
      args->quic_cfg.mp_ack_on_any_path = 1;
      break;

    case 'W':
      LOGD("Args", "TACK: on");
      args->quic_cfg.mp_tack = 1;
      break;

    case 'X':
      LOGD("Args", "ACK scheduling: on");
      args->quic_cfg.mp_ack_schedule = 1;
      break;

    case 'I':
      LOGD("Args", "QoE ACK redundant send: on");
      args->quic_cfg.qoe_ack_minrtt_schedule = 1;
      break;

    case 'Y':
      LOGD("Args", "attach stream on specific path: on");
      args->quic_cfg.mp_scheduler_t = 1;
      break;

    case 's':
      LOGD("Args", "mp scheduler: %s", optarg);
      strncpy(args->quic_cfg.mp_sched, optarg, 32);
      args->quic_cfg.mp_sched[31] = '\0';
      break;

    case 'R':
      LOGD("Args", "reinjection: %s", optarg);
      args->quic_cfg.reinjection = atoi(optarg);
      break;

    case 'O':
      LOGD("Args", "mp recv window: %s", optarg);
      args->quic_cfg.mp_recv_window = atoi(optarg);
      break;

    case 'F':
      LOGD("Args", "mtu: %s", optarg);
      args->quic_cfg.max_pkt_sz = atoi(optarg);
      break;

    case 'G':
      LOGD("Args", "switch-model path: %s", optarg);
      strncpy(args->video_cfg.switch_models_path, optarg,
              sizeof(args->video_cfg.switch_models_path) - 1);
      args->video_cfg.switch_models_path[sizeof(args->video_cfg.switch_models_path) - 1] = '\0';
      break;

    case 'g':
      LOGD("Args", "global switch-model path: %s", optarg);
      strncpy(args->video_cfg.global_switch_models_path, optarg,
              sizeof(args->video_cfg.global_switch_models_path) - 1);
      args->video_cfg.global_switch_models_path[sizeof(args->video_cfg.global_switch_models_path) - 1] = '\0';
      break;

    case 'L':
      LOGD("Args", "allocation lambda: %s", optarg);
      args->video_cfg.lambda = atoi(optarg);
      break;

    case 'K':
      LOGD("Args", "ack scheduler k: %s", optarg);
      args->quic_cfg.mp_ack_k = atof(optarg);
      break;

    case 'J':
      LOGD("Args", "SMDP active K: %s", optarg);
      args->video_cfg.smdp_k = atoi(optarg);
      if (args->video_cfg.smdp_k < XQC_SMDP_MIN_K) {
        args->video_cfg.smdp_k = XQC_SMDP_MIN_K;
      }
      if (args->video_cfg.smdp_k > XQC_SMDP_MAX_K) {
        args->video_cfg.smdp_k = XQC_SMDP_MAX_K;
      }
      break;

    case 'k':
      LOGD("Args", "uniform switch-time [0, %s)", optarg);
      args->video_cfg.uniform_sample = atof(optarg);
      break;

    case 'H':
      LOGD("Args", "SMDP horizon (steps): %s", optarg);
      args->video_cfg.smdp_horizon = atoi(optarg);
      break;

    case 'B':
      LOGD("Args", "download video count: %s", optarg);
      args->video_cfg.download_video_count = atoi(optarg);
      if (args->video_cfg.download_video_count < XPLAYER_PLAY_VIDEO_COUNT) {
        args->video_cfg.download_video_count = XPLAYER_PLAY_VIDEO_COUNT;
      }
      if (args->video_cfg.download_video_count > VIDEO_SIZE) {
        args->video_cfg.download_video_count = VIDEO_SIZE;
      }
      break;

    case 'Q':
      LOGD("Args", "preload algorithm: %s", optarg);
      xqc_player_set_preload_algo(&args->video_cfg, optarg);
      break;

    case 'u':
      LOGD("Args", "Amphi min play probability: %s", optarg);
      args->video_cfg.amphi_min_play_prob = atof(optarg);
      if (!isfinite(args->video_cfg.amphi_min_play_prob)) {
        args->video_cfg.amphi_min_play_prob =
            XQC_AMPHI_MIN_PLAY_PROB_DEFAULT;
      }
      if (args->video_cfg.amphi_min_play_prob < 0.0) {
        args->video_cfg.amphi_min_play_prob = 0.0;
      }
      if (args->video_cfg.amphi_min_play_prob > 1.0) {
        args->video_cfg.amphi_min_play_prob = 1.0;
      }
      break;

    case 'z':
      LOGD("Args", "ABR decision trace: %s", optarg);
      strncpy(args->video_cfg.abr_decision_trace_path, optarg,
              sizeof(args->video_cfg.abr_decision_trace_path) - 1);
      args->video_cfg.abr_decision_trace_path[
          sizeof(args->video_cfg.abr_decision_trace_path) - 1] = '\0';
      break;

    case 'A':
      LOGD("Args", "ABR override: throughput");
      args->video_cfg.abr_cli_override = 1;
      args->video_cfg.abr_select = xqc_abr_select_throughput;
      break;

    case 'E':
      LOGD("Args", "switch seed: %s", optarg);
      args->video_cfg.rand_seed = atoi(optarg);
      break;

    case 'e':
      LOGD("Args", "deterministic user operations: on");
      args->video_cfg.enable_user_ops = 1;
      break;

    default:
      LOGD("Args", "unknown option: %c", ch);
      xqc_player_usage(argc, argv);
      return;
    }
  }
}
