#!/usr/bin/env bash
set -euo pipefail

script_dir="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
project_root="$(dirname -- "$script_dir")"
cpp_root="$project_root/xquic/src/main/cpp"
player_root="$project_root/xquic/src/main/cpp/xplayer/upstream"
player_tests="$project_root/xquic/src/main/cpp/xplayer/tests"
xquic_include="$project_root/xquic/src/main/cpp/share_libs/include"
switch_models="$project_root/app/src/main/assets/switch_models"
gamora_model="$project_root/app/src/main/assets/gamora/policy_v1.xgp"
gamora_golden="$cpp_root/xplayer/android/tests/data/gamora_policy_v1_golden.json"
host_cc="${CC:-cc}"
test_tmp="$(mktemp -d "${TMPDIR:-/tmp}/xplayer-host-tests.XXXXXX")"

cleanup() {
    rm -rf -- "$test_tmp"
}
trap cleanup EXIT INT TERM

includes=(
    -I "$player_root"
    -I "$player_root/abr"
    -I "$player_root/allocation"
    -I "$player_root/network"
    -I "$player_root/parser"
    -I "$player_root/preload"
    -I "$player_root/util"
    -I "$player_root/video"
    -I "$player_root/xplayer"
    -I "$xquic_include"
)
common_flags=(-std=c11 -O2 -Wall -Wextra)
bridge_test_flags=(
    -std=c11
    -O1
    -g
    -Wall
    -Wextra
    -Werror
    -fsanitize=address,undefined
    -fno-omit-frame-pointer
)

"$host_cc" -std=c11 -O2 -Wall -Wextra -Werror \
    -I "$cpp_root/main/include" \
    "$cpp_root/main/tests/xquic_url_test.c" \
    -o "$test_tmp/xquic_url_test"
"$test_tmp/xquic_url_test"

"$host_cc" "${common_flags[@]}" "${includes[@]}" \
    "$player_root/xplayer/xplayer_user_ops.c" \
    "$player_root/xplayer/xplayer_user_ops_unit_test.c" \
    -lm -o "$test_tmp/user_ops_unit_test"
"$test_tmp/user_ops_unit_test"

"$host_cc" "${common_flags[@]}" "${includes[@]}" \
    "$player_root/parser/xqc_mp4_frag.c" \
    "$player_root/parser/xqc_mp4_box.c" \
    "$player_root/parser/xqc_mp4_common.c" \
    "$player_root/parser/xqc_mp4_frag_unit_test.c" \
    -lm -o "$test_tmp/mp4_frag_unit_test"
"$test_tmp/mp4_frag_unit_test"

"$host_cc" "${common_flags[@]}" "${includes[@]}" \
    "$player_root/video/xqc_video_ctx.c" \
    "$player_root/video/xqc_video_buffer.c" \
    "$player_root/video/xqc_video_switch_model.c" \
    "$player_root/parser/xqc_mp4_frag.c" \
    "$player_root/parser/xqc_mp4_box.c" \
    "$player_root/parser/xqc_mp4_common.c" \
    "$player_root/util/xplayer_log.c" \
    "$player_root/util/xplayer_util.c" \
    "$player_root/video/xqc_video_ctx_unit_test.c" \
    -lm -o "$test_tmp/video_ctx_unit_test"
"$test_tmp/video_ctx_unit_test"

smdp_sources=(
    "$player_root/allocation/xqc_smdp_abr.c"
    "$player_root/allocation/xqc_smdp_allocation.c"
    "$player_root/allocation/xqc_smdp_abr_cache.c"
    "$player_root/allocation/xqc_smdp_candidate.c"
    "$player_root/allocation/xqc_smdp_search.c"
    "$player_root/allocation/xqc_smdp_eval.c"
    "$player_root/allocation/xqc_smdp_memo.c"
    "$player_root/allocation/xqc_smdp_opt.c"
    "$player_root/allocation/xqc_smdp_state.c"
    "$player_root/allocation/xqc_smdp_switch.c"
    "$player_root/abr/xqc_abr_amphi.c"
    "$player_root/abr/xqc_abr_bandwidth_estimator.c"
    "$player_root/abr/xqc_abr_common.c"
    "$player_root/abr/xqc_abr_util.c"
    "$player_root/abr/xqc_abr_dashlet_mpc.c"
    "$player_root/abr/xqc_abr_throughput.c"
    "$player_root/video/xqc_video_ctx.c"
    "$player_root/video/xqc_video_buffer.c"
    "$player_root/video/xqc_video_switch_model.c"
    "$player_root/parser/xqc_mp4_frag.c"
    "$player_root/parser/xqc_mp4_box.c"
    "$player_root/parser/xqc_mp4_common.c"
    "$player_root/network/xqc_request_queue.c"
    "$player_root/preload/xqc_video_oracle.c"
    "$player_root/util/xplayer_log.c"
    "$player_root/util/xplayer_util.c"
    "$player_tests/xplayer_mpd_test_support.c"
    "$player_root/allocation/xqc_smdp_unit_test.c"
)
"$host_cc" "${common_flags[@]}" "${includes[@]}" \
    "${smdp_sources[@]}" -lm -lpthread -o "$test_tmp/smdp_unit_test"
"$test_tmp/smdp_unit_test"

"$host_cc" "${common_flags[@]}" "${includes[@]}" \
    "$player_root/video/xqc_video_switch_model.c" \
    "$player_tests/xplayer_switch_model_golden_test.c" \
    -lm -o "$test_tmp/switch_model_golden_test"
"$test_tmp/switch_model_golden_test" "$switch_models"

"$host_cc" "${bridge_test_flags[@]}" -Wno-deprecated-declarations -pthread \
    -I "$player_root/preload" \
    -I "$cpp_root/share_libs/include" \
    "$player_root/preload/xqc_gamora_policy.c" \
    "$cpp_root/share_libs/src/cJSON.c" \
    "$cpp_root/xplayer/android/tests/xplayer_gamora_policy_test.c" \
    -lm -o "$test_tmp/gamora_policy_test"
"$test_tmp/gamora_policy_test" "$gamora_model" "$gamora_golden"

"$host_cc" "${bridge_test_flags[@]}" -pthread \
    -I "$cpp_root" \
    "$cpp_root/xplayer_bridge/xplayer_segment_store.c" \
    "$cpp_root/xplayer_bridge/tests/xplayer_segment_store_test.c" \
    -o "$test_tmp/segment_store_test"
segment_log="$test_tmp/segment-store.log"
"$test_tmp/segment_store_test" 2>"$segment_log"
if ! grep -q '\[XPlayerBridge\].*store open' "$segment_log" \
    || ! grep -q 'result=EOF(-1)' "$segment_log"; then
    echo "SegmentStore diagnostic log coverage failed" >&2
    exit 1
fi
if grep -Eq 'diagnostic-user|diagnostic-password|diagnostic-secret' \
    "$segment_log"; then
    echo "SegmentStore diagnostics exposed a URI credential or query" >&2
    exit 1
fi

# JNI lifecycle regression: playback_event deliberately blocks in a fake
# provider until destroy can issue request_stop.  The test runs 1000 timed
# rounds and asserts that core destruction happens only after the acquired JNI
# call returns.  Resolve jni.h from the active JDK rather than hard-coding a
# developer-specific installation path.
java_home="${JAVA_HOME:-}"
if [[ -z "$java_home" && -x /usr/libexec/java_home ]]; then
    java_home="$(/usr/libexec/java_home)"
fi
case "$(uname -s)" in
    Darwin) jni_platform=darwin ;;
    Linux) jni_platform=linux ;;
    *)
        echo "unsupported JNI host platform: $(uname -s)" >&2
        exit 1
        ;;
esac
if [[ -z "$java_home" || ! -f "$java_home/include/jni.h" \
      || ! -d "$java_home/include/$jni_platform" ]]; then
    echo "JAVA_HOME must point to a JDK with host JNI headers" >&2
    exit 1
fi
"$host_cc" "${bridge_test_flags[@]}" -pthread \
    -DXPLAYER_BRIDGE_LOG_DISABLE=1 \
    -I "$cpp_root" \
    -I "$java_home/include" \
    -I "$java_home/include/$jni_platform" \
    "$cpp_root/xplayer_bridge/tests/native_xplayer_lifecycle_race_test.c" \
    "$cpp_root/xplayer_bridge/xplayer_segment_store.c" \
    -o "$test_tmp/native_xplayer_lifecycle_race_test"
"$test_tmp/native_xplayer_lifecycle_race_test"

# Provider-specific policy/state and downloader task-queue tests live beside
# the Android adapter. Run their ordinary and sanitizer-enabled entry point
# from the same top-level command so newly added native regressions cannot be
# left as unexecuted source files.
XPLAYER_SANITIZE=1 sh "$cpp_root/xplayer/android/tests/run_host_tests.sh"

echo "xplayer host tests passed"
