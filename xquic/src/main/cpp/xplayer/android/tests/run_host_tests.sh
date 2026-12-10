#!/bin/sh
set -eu

test_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cpp_root=$(CDPATH= cd -- "$test_dir/../../.." && pwd)
host_cc=${CC:-cc}
test_tmp=$(mktemp -d "${TMPDIR:-/tmp}/xplayer-host-tests.XXXXXX")

cleanup()
{
    rm -f "$test_tmp/segment_store_smoke"
    rm -f "$test_tmp/audio_timeline_smoke"
    rm -f "$test_tmp/playback_task_race_smoke"
    rm -f "$test_tmp/telemetry_smoke"
    rm -f "$test_tmp/reference_qoe_smoke"
    rm -f "$test_tmp/downloader_post_smoke"
    rm -f "$test_tmp/downloader_close_smoke"
    if [ -d "$test_tmp/segment_store_smoke.dSYM" ]; then
        rm -R "$test_tmp/segment_store_smoke.dSYM"
    fi
    if [ -d "$test_tmp/audio_timeline_smoke.dSYM" ]; then
        rm -R "$test_tmp/audio_timeline_smoke.dSYM"
    fi
    if [ -d "$test_tmp/playback_task_race_smoke.dSYM" ]; then
        rm -R "$test_tmp/playback_task_race_smoke.dSYM"
    fi
    if [ -d "$test_tmp/telemetry_smoke.dSYM" ]; then
        rm -R "$test_tmp/telemetry_smoke.dSYM"
    fi
    if [ -d "$test_tmp/reference_qoe_smoke.dSYM" ]; then
        rm -R "$test_tmp/reference_qoe_smoke.dSYM"
    fi
    if [ -d "$test_tmp/downloader_post_smoke.dSYM" ]; then
        rm -R "$test_tmp/downloader_post_smoke.dSYM"
    fi
    if [ -d "$test_tmp/downloader_close_smoke.dSYM" ]; then
        rm -R "$test_tmp/downloader_close_smoke.dSYM"
    fi
    rmdir "$test_tmp"
}
trap cleanup EXIT HUP INT TERM

case "$(uname -s)" in
    Darwin) section_gc='-Wl,-dead_strip' ;;
    *) section_gc='-Wl,--gc-sections' ;;
esac

sanitize_flags=''
if [ "${XPLAYER_TSAN:-0}" = 1 ]; then
    sanitize_flags='-g -fno-omit-frame-pointer -fsanitize=thread'
elif [ "${XPLAYER_SANITIZE:-0}" = 1 ]; then
    sanitize_flags='-g -fno-omit-frame-pointer -fsanitize=address,undefined'
fi

common_flags="-std=c11 -O1 -Wall -Wextra -Werror -pthread $sanitize_flags"

# Distinct MPD A/B, cancelled generation, new-visit waiter, and transfer reuse
# policy. The store implementation is compiled directly so no Android runtime
# is needed.
# shellcheck disable=SC2086
"$host_cc" $common_flags \
    -I "$cpp_root/xplayer_bridge" \
    -I "$cpp_root/xplayer/android" \
    "$test_dir/xplayer_segment_store_smoke.c" \
    "$cpp_root/xplayer_bridge/xplayer_segment_store.c" \
    -o "$test_tmp/segment_store_smoke"
perl -e 'alarm shift; exec @ARGV' 30 "$test_tmp/segment_store_smoke"

# Audio uses a fixed representation outside ABR. Its companion Range is chosen
# by overlap against real video/audio SIDX presentation intervals because AAC
# access units do not necessarily end on an exact two-second boundary.
# shellcheck disable=SC2086
"$host_cc" $common_flags \
    -I "$cpp_root/xplayer/upstream/parser" \
    -I "$cpp_root/xplayer/upstream/video" \
    "$test_dir/xplayer_audio_timeline_smoke.c" \
    "$cpp_root/xplayer/upstream/parser/xqc_mp4_index.c" \
    "$cpp_root/xplayer/upstream/parser/xqc_mp4_common.c" \
    -o "$test_tmp/audio_timeline_smoke"
perl -e 'alarm shift; exec @ARGV' 30 "$test_tmp/audio_timeline_smoke"

# This includes the provider translation unit and exercises its exact
# completion-vs-loop-close synchronization, successful-post/stop wakeup,
# partial cancel/back state repair, seeded ten-source mapping, and the legacy
# source-0 clone fallback used only beyond the supplied metadata window.
# shellcheck disable=SC2086
"$host_cc" $common_flags -Wno-unused-function \
    -ffunction-sections -fdata-sections \
    -DXPLAYER_ANDROID=1 -DXPLAYER_HAS_LIBXML2=1 \
    -I "$cpp_root/xplayer/platform/include" \
    -I "$cpp_root/xplayer/upstream" \
    -I "$cpp_root/xplayer/upstream/xplayer" \
    -I "$cpp_root/xplayer/upstream/util" \
    -I "$cpp_root/xplayer/upstream/abr" \
    -I "$cpp_root/xplayer/upstream/video" \
    -I "$cpp_root/xplayer/upstream/parser" \
    -I "$cpp_root/xplayer/upstream/preload" \
    -I "$cpp_root/xplayer/upstream/network" \
    -I "$cpp_root/xplayer/upstream/allocation" \
    -I "$cpp_root/xplayer_bridge" \
    -I "$cpp_root/share_libs/include" \
    -I "$cpp_root/share_libs/include/ev" \
    "$test_dir/xplayer_playback_task_race_smoke.c" \
    "$cpp_root/xplayer_bridge/xplayer_segment_store.c" \
    "$cpp_root/xplayer/upstream/xplayer/xplayer_init.c" \
    "$cpp_root/xplayer/upstream/xplayer/xplayer_request.c" \
    "$cpp_root/xplayer/upstream/abr/xqc_abr_util.c" \
    "$cpp_root/xplayer/upstream/abr/xqc_abr_bandwidth_estimator.c" \
    "$cpp_root/xplayer/upstream/util/xplayer_log.c" \
    "$cpp_root/xplayer/upstream/util/xplayer_util.c" \
    "$cpp_root/xplayer/upstream/video/xqc_video_ctx.c" \
    "$cpp_root/xplayer/upstream/video/xqc_video_buffer.c" \
    $section_gc -o "$test_tmp/playback_task_race_smoke"
perl -e 'alarm shift; exec @ARGV' 30 "$test_tmp/playback_task_race_smoke"

# Native -> JNI telemetry schema: mandatory scalar fields, first full cache
# image, row-major state/representation arrays, state transitions, real
# validity flags, and the 100 ms non-forced progress throttle.
# shellcheck disable=SC2086
"$host_cc" $common_flags -Wno-unused-function \
    -ffunction-sections -fdata-sections \
    -DXPLAYER_ANDROID=1 -DXPLAYER_HAS_LIBXML2=1 \
    -I "$cpp_root/xplayer/platform/include" \
    -I "$cpp_root/xplayer/upstream" \
    -I "$cpp_root/xplayer/upstream/xplayer" \
    -I "$cpp_root/xplayer/upstream/util" \
    -I "$cpp_root/xplayer/upstream/abr" \
    -I "$cpp_root/xplayer/upstream/video" \
    -I "$cpp_root/xplayer/upstream/parser" \
    -I "$cpp_root/xplayer/upstream/preload" \
    -I "$cpp_root/xplayer/upstream/network" \
    -I "$cpp_root/xplayer/upstream/allocation" \
    -I "$cpp_root/xplayer_bridge" \
    -I "$cpp_root/share_libs/include" \
    -I "$cpp_root/share_libs/include/ev" \
    "$test_dir/xplayer_telemetry_smoke.c" \
    "$cpp_root/xplayer_bridge/xplayer_segment_store.c" \
    "$cpp_root/xplayer/upstream/abr/xqc_abr_util.c" \
    "$cpp_root/xplayer/upstream/util/xplayer_log.c" \
    "$cpp_root/xplayer/upstream/util/xplayer_util.c" \
    $section_gc -o "$test_tmp/telemetry_smoke"
perl -e 'alarm shift; exec @ARGV' 30 "$test_tmp/telemetry_smoke"

# Exact reference xqc_log_qoe calculation, including per-video details,
# ten-video aggregation, bitrate-switch penalty, user-op override, waste, and
# invalid-number rejection. The production calculator is linked directly.
# shellcheck disable=SC2086
"$host_cc" $common_flags \
    -I "$cpp_root/xplayer/upstream" \
    -I "$cpp_root/xplayer/upstream/xplayer" \
    -I "$cpp_root/xplayer/upstream/util" \
    -I "$cpp_root/xplayer/upstream/abr" \
    -I "$cpp_root/xplayer/upstream/video" \
    -I "$cpp_root/xplayer/upstream/parser" \
    -I "$cpp_root/xplayer/upstream/network" \
    -I "$cpp_root/xplayer/upstream/allocation" \
    -I "$cpp_root/share_libs/include" \
    "$test_dir/xplayer_reference_qoe_smoke.c" \
    "$cpp_root/xplayer/upstream/xplayer/xplayer_qoe.c" \
    -lm -o "$test_tmp/reference_qoe_smoke"
perl -e 'alarm shift; exec @ARGV' 30 "$test_tmp/reference_qoe_smoke"

# Task enqueue/wakeup ownership: success, EAGAIN-as-accepted, and fatal-write
# precise unlink (the caller retains user_ctx on failure).
# shellcheck disable=SC2086
"$host_cc" $common_flags -Wno-unused-function -Wno-pointer-sign \
    -Wno-unused-but-set-variable -ffunction-sections -fdata-sections \
    -DXPLAYER_ANDROID=1 -DXPLAYER_HAS_LIBXML2=1 \
    -I "$cpp_root/xplayer/platform/include" \
    -I "$cpp_root/xplayer/upstream" \
    -I "$cpp_root/xplayer/upstream/xplayer" \
    -I "$cpp_root/xplayer/upstream/util" \
    -I "$cpp_root/xplayer/upstream/abr" \
    -I "$cpp_root/xplayer/upstream/video" \
    -I "$cpp_root/xplayer/upstream/parser" \
    -I "$cpp_root/xplayer/upstream/preload" \
    -I "$cpp_root/xplayer/upstream/network" \
    -I "$cpp_root/xplayer/upstream/allocation" \
    -I "$cpp_root/share_libs/include" \
    -I "$cpp_root/share_libs/include/ev" \
    "$test_dir/xplayer_downloader_post_smoke.c" \
    "$cpp_root/xplayer/upstream/util/xplayer_log.c" \
    "$cpp_root/xplayer/upstream/util/xplayer_util.c" \
    $section_gc -o "$test_tmp/downloader_post_smoke"
perl -e 'alarm shift; exec @ARGV' 30 "$test_tmp/downloader_post_smoke"

# XQUIC ingress clock domain and H3 lifecycle: synchronous/asynchronous close,
# duplicate completion, terminal drain/reentrant-send rejection, teardown
# callback suppression, and send_headers failure ownership.
# shellcheck disable=SC2086
"$host_cc" $common_flags -Wno-unused-function -Wno-pointer-sign \
    -Wno-unused-but-set-variable -ffunction-sections -fdata-sections \
    -DXPLAYER_ANDROID=1 -DXPLAYER_HAS_LIBXML2=1 \
    -I "$cpp_root/xplayer/platform/include" \
    -I "$cpp_root/xplayer/upstream" \
    -I "$cpp_root/xplayer/upstream/xplayer" \
    -I "$cpp_root/xplayer/upstream/util" \
    -I "$cpp_root/xplayer/upstream/abr" \
    -I "$cpp_root/xplayer/upstream/video" \
    -I "$cpp_root/xplayer/upstream/parser" \
    -I "$cpp_root/xplayer/upstream/preload" \
    -I "$cpp_root/xplayer/upstream/network" \
    -I "$cpp_root/xplayer/upstream/allocation" \
    -I "$cpp_root/share_libs/include" \
    -I "$cpp_root/share_libs/include/ev" \
    "$test_dir/xplayer_downloader_close_smoke.c" \
    "$cpp_root/xplayer/upstream/util/xplayer_log.c" \
    "$cpp_root/xplayer/upstream/util/xplayer_util.c" \
    $section_gc -o "$test_tmp/downloader_close_smoke"
perl -e 'alarm shift; exec @ARGV' 30 "$test_tmp/downloader_close_smoke"

echo "xplayer host tests passed"
