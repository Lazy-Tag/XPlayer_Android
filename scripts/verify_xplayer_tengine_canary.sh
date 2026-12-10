#!/usr/bin/env bash

set -Eeuo pipefail

TARGET_HOST="${TARGET_HOST:-media.invalid}"
REMOTE_ROOT="${REMOTE_ROOT:-/srv/xplayer-tengine}"
CANARY_PORT="${CANARY_PORT:-443}"
EXPECTED_XQUIC_SHA256="${EXPECTED_XQUIC_SHA256:--}"

case "$TARGET_HOST" in
    ""|*[!A-Za-z0-9_.@-]*) printf 'unsafe TARGET_HOST\n' >&2; exit 1 ;;
esac
[[ "$CANARY_PORT" =~ ^[0-9]+$ ]] && (( CANARY_PORT >= 1 && CANARY_PORT <= 65535 )) \
    || { printf 'invalid CANARY_PORT\n' >&2; exit 1; }

ssh -o ConnectTimeout=15 "$TARGET_HOST" bash -s -- \
    "$REMOTE_ROOT" "$CANARY_PORT" "$EXPECTED_XQUIC_SHA256" <<'VERIFY'
set -Eeuo pipefail
root="$1"
port="$2"
expected_xquic_sha="$3"
binary="$root/current/sbin/tengine"
lib="$root/current/lib/libxquic.so"
metadata="$root/current/BUILD-METADATA.txt"
release="$(readlink -f "$root/current")"
quic_config="$root/current/conf/tengine.conf"
tcp_config="$root/current/conf/tengine-tcp.conf"
quic_pid_file="$root/run/tengine-quic.pid"
tcp_pid_file="$root/run/tengine-tcp.pid"

[[ -x "$binary" && -s "$lib" && -s "$metadata" \
    && -s "$quic_config" && -s "$tcp_config" ]] \
    || { printf 'canary runtime is incomplete\n' >&2; exit 1; }
"$root/xplayer_tengine_service.sh" status
"$root/xplayer_tengine_service.sh" test
"$root/xplayer_tengine_service.sh" health

quic_pid="$(cat "$quic_pid_file")"
tcp_pid="$(cat "$tcp_pid_file")"
for process in "quic:$quic_pid:conf/tengine.conf" \
    "tcp:$tcp_pid:conf/tengine-tcp.conf"; do
    IFS=: read -r label pid config <<<"$process"
    [[ "$pid" =~ ^[1-9][0-9]*$ ]] && kill -0 "$pid" || {
        printf 'invalid or stopped %s master pid=%s\n' "$label" "$pid" >&2
        exit 1
    }
    args="$(ps -o args= -p "$pid")"
    [[ "$args" == *'nginx: master process'* && "$args" == *"-c $config"* ]] || {
        printf 'unexpected %s master command: %s\n' "$label" "$args" >&2
        exit 1
    }
done
[[ "$quic_pid" != "$tcp_pid" ]] || {
    printf 'QUIC and TCP fallback unexpectedly share one master process\n' >&2
    exit 1
}

# Tengine opens the UDP socket before it forks, then the worker inherits it.
# Depending on procfs visibility, `ss -p` may omit the owner even when both
# processes belong to the deploy user. Verify the process tree and the actual
# listening socket instead of coupling health to optional owner output.
udp_listener_ready=0
tcp_listener_ready=0
quic_worker_ready=0
tcp_worker_ready=0
for _ in $(seq 1 100); do
    if pgrep -P "$quic_pid" -f 'nginx: worker process' >/dev/null; then
        quic_worker_ready=1
    fi
    if pgrep -P "$tcp_pid" -f 'nginx: worker process' >/dev/null; then
        tcp_worker_ready=1
    fi
    if ss -H -lun | awk -v suffix=":$port" '
        length($4) >= length(suffix) &&
        substr($4, length($4) - length(suffix) + 1) == suffix {
            found = 1
        }
        END { exit(found ? 0 : 1) }
    '; then
        udp_listener_ready=1
    fi
    if ss -H -ltn | awk -v suffix=":$port" '
        length($4) >= length(suffix) &&
        substr($4, length($4) - length(suffix) + 1) == suffix {
            found = 1
        }
        END { exit(found ? 0 : 1) }
    '; then
        tcp_listener_ready=1
    fi
    (( quic_worker_ready == 1 && tcp_worker_ready == 1 \
        && udp_listener_ready == 1 && tcp_listener_ready == 1 )) && break
    sleep 0.1
done
(( quic_worker_ready == 1 )) || {
    printf 'Tengine QUIC worker is not running under master pid=%s\n' "$quic_pid" >&2
    exit 1
}
(( tcp_worker_ready == 1 )) || {
    printf 'Tengine TCP worker is not running under master pid=%s\n' "$tcp_pid" >&2
    exit 1
}
(( udp_listener_ready == 1 )) || {
    printf 'Tengine is not listening on UDP/%s\n' "$port" >&2
    exit 1
}
(( tcp_listener_ready == 1 )) || {
    printf 'Tengine is not listening on TCP/%s\n' "$port" >&2
    exit 1
}
if (( port < 1024 )); then
    getcap "$binary" \
        | grep -E 'cap_net_bind_service(=|[^[:space:]]*,).*ep' >/dev/null || {
            printf 'Tengine lacks CAP_NET_BIND_SERVICE for UDP/%s\n' "$port" >&2
            exit 1
        }
    grep -Fx 'low_port_capability=cap_net_bind_service=ep' "$metadata" >/dev/null
fi
for pid in "$quic_pid" "$tcp_pid"; do
    for fd in /proc/"$pid"/fd/*; do
        [[ "$(readlink "$fd" 2>/dev/null || true)" != "$root/run/service.lock" ]] || {
            printf 'Tengine pid=%s inherited the service-manager lock on fd %s\n' \
                "$pid" "$(basename "$fd")" >&2
            exit 1
        }
    done
done

actual_xquic_sha="$(sha256sum "$lib" | awk '{print $1}')"
metadata_xquic_sha="$(awk -F= '$1 == "libxquic_sha256" {print $2; found=1; exit}
    END {if (!found) exit 1}' "$metadata")"
[[ "$actual_xquic_sha" == "$metadata_xquic_sha" ]] || {
    printf 'runtime SO does not match release metadata: actual=%s metadata=%s\n' \
        "$actual_xquic_sha" "$metadata_xquic_sha" >&2
    exit 1
}
[[ "$expected_xquic_sha" != "-" ]] || expected_xquic_sha="$metadata_xquic_sha"
[[ "$actual_xquic_sha" == "$expected_xquic_sha" ]] || {
    printf 'unexpected libxquic.so SHA-256: %s\n' "$actual_xquic_sha" >&2
    exit 1
}
grep -Fx 'xquic_compiler_host=Devbox' "$metadata" >/dev/null
grep -Fx 'devbox_source_uploaded=false' "$metadata" >/dev/null
grep -Fx 'build_host=Aliyun' "$metadata" >/dev/null
grep -Fx 'xplayer_logic_observability=true' "$metadata" >/dev/null
grep -Fx "browser_tcp_port=$port" "$metadata" >/dev/null
grep -Fx 'process_topology=split-quic-udp-and-tcp-fallback' "$metadata" >/dev/null
grep -F 'pipe:rollback' "$quic_config" | grep -F 'error-quic.log' >/dev/null
grep -F 'pipe:rollback' "$quic_config" | grep -F 'access-quic.log' >/dev/null
grep -F 'pipe:rollback' "$quic_config" | grep -F 'xquic.log' >/dev/null
grep -F 'pipe:rollback' "$tcp_config" | grep -F 'error-tcp.log' >/dev/null
grep -F 'pipe:rollback' "$tcp_config" | grep -F 'access-tcp.log' >/dev/null
grep -F 'xquic_log_file /dev/null;' "$quic_config" >/dev/null
grep -Eq "^[[:space:]]*listen[[:space:]]+$port[[:space:]].*xquic" "$quic_config"
if grep -Eq "^[[:space:]]*listen[[:space:]]+$port[[:space:]].*ssl" "$quic_config"; then
    printf 'QUIC process config must not contain a conventional TLS listener\n' >&2
    exit 1
fi
grep -Eq "^[[:space:]]*listen[[:space:]]+$port[[:space:]].*ssl" "$tcp_config"
if grep -Eq "^[[:space:]]*listen[[:space:]]+$port[[:space:]].*xquic" "$tcp_config"; then
    printf 'TCP fallback config must not contain an XQUIC listener\n' >&2
    exit 1
fi
if find "$release" -type f \
    \( -name '*.c' -o -name '*.cc' -o -name '*.cpp' -o -name '*.h' \) \
    -print -quit | grep -q .; then
    printf 'source file unexpectedly present in runtime release: %s\n' "$release" >&2
    exit 1
fi

for symbol in xqc_chorus_scheduler_cb xqc_chorus_reinj_ctl_cb \
    xqc_h3_request_set_qoe_video_index xqc_h3_request_set_chorus_expected_time; do
    nm -D --defined-only "$lib" | awk '{print $3}' | sed 's/@@.*//' \
        | grep -Fx "$symbol" >/dev/null || {
            printf 'missing runtime symbol: %s\n' "$symbol" >&2
            exit 1
        }
done
ldd "$binary" | grep -F 'not found' && exit 1 || true
ldd "$binary" | grep -F "$root/current/lib/libxquic.so" >/dev/null

media="$root/current/MEDIA_ROOT"
media_4k="$root/current/MEDIA_4K_ROOT"
[[ -f "$media/resource/playlist.json" ]] || {
    printf 'missing media playlist through release binding: %s\n' "$media" >&2
    exit 1
}
[[ -f "$media_4k/playlist.json" ]] || {
    printf 'missing isolated 4K playlist through release binding: %s\n' "$media_4k" >&2
    exit 1
}
headers="$(mktemp)"
body="$(mktemp)"
trap 'rm -f "$headers" "$body"' EXIT
status="$(curl --silent --show-error --insecure --http1.1 \
    --connect-timeout 5 --max-time 10 \
    --dump-header "$headers" --output "$body" \
    --write-out '%{http_code}' \
    "https://127.0.0.1:$port/v1/xplayer/feed")"
[[ "$status" == "200" ]] && grep -q '"schemaVersion"' "$body" || {
    printf 'TCP feed API probe failed: status=%s bytes=%s\n' \
        "$status" "$(wc -c < "$body" | tr -d ' ')" >&2
    exit 1
}
grep -q '"mediaBasePath"[[:space:]]*:[[:space:]]*"/resource/"' "$body" || {
    printf 'feed API did not provide canonical mediaBasePath\n' >&2
    exit 1
}
audio_path="$(python3 - "$body" "$media/resource" <<'PY'
import json
import sys
from pathlib import Path, PurePosixPath

feed = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
resource = Path(sys.argv[2])
if feed.get("formatId") != "xplayer-avc-aac-segmentbase-2s-variable-ladder-v3":
    raise SystemExit("feed formatId is not the A/V format")
if feed.get("ladderProfile") != "bbb-fixed-6-v1":
    raise SystemExit("standard feed does not declare bbb-fixed-6-v1")
if feed.get("audioRepresentation") != {
        "id": "a0_128k", "bandwidth": 128000, "codecs": "mp4a.40.2",
        "sampleRate": 48000, "channels": 2}:
    raise SystemExit("feed fixed AAC representation is missing or invalid")
videos = feed.get("videos")
if not isinstance(videos, list) or len(videos) != 10:
    raise SystemExit("feed must contain ten videos")
expected = [300000, 750000, 1200000, 1850000, 2850000, 4300000]
for video in videos:
    representations = video.get("representations")
    actual = [item.get("bandwidth") for item in representations
              if isinstance(item, dict)] if isinstance(representations, list) else []
    if actual != expected:
        raise SystemExit(f"invalid fixed BBB ladder for {video.get('id')}: {actual}")
    manifest = resource / PurePosixPath(video["mpdPath"])
    audio = manifest.parent / "a0_128k.mp4"
    if not manifest.is_file() or not audio.is_file() or audio.stat().st_size <= 0:
        raise SystemExit(f"missing MPD/fixed AAC resource for {video.get('id')}")
first = PurePosixPath(videos[0]["mpdPath"]).parent / "a0_128k.mp4"
print("/resource/" + first.as_posix())
PY
)"
tr -d '\r' < "$headers" \
    | grep -Eiq "^Alt-Svc:[[:space:]]*h3=\":${port}\";[[:space:]]*ma=86400$" || {
        printf 'TCP browser response did not advertise HTTP/3 on UDP/%s\n' "$port" >&2
        exit 1
    }
rm -f "$headers" "$body"
trap - EXIT

audio_headers="$(mktemp)"
audio_body="$(mktemp)"
trap 'rm -f "$audio_headers" "$audio_body"' EXIT
audio_status="$(curl --silent --show-error --insecure --http1.1 \
    --connect-timeout 5 --max-time 10 --range 0-31 \
    --dump-header "$audio_headers" --output "$audio_body" \
    --write-out '%{http_code}' "https://127.0.0.1:$port$audio_path")"
[[ "$audio_status" == "206" && "$(wc -c < "$audio_body" | tr -d ' ')" == "32" ]] || {
    printf 'fixed AAC Range probe failed: path=%s status=%s bytes=%s\n' \
        "$audio_path" "$audio_status" "$(wc -c < "$audio_body" | tr -d ' ')" >&2
    exit 1
}
rm -f "$audio_headers" "$audio_body"
trap - EXIT

four_k_body="$(mktemp)"
trap 'rm -f "$four_k_body"' EXIT
four_k_status="$(curl --silent --show-error --insecure --http1.1 \
    --connect-timeout 5 --max-time 10 --output "$four_k_body" \
    --write-out '%{http_code}' \
    "https://127.0.0.1:$port/v1/xplayer/feed-4k")"
[[ "$four_k_status" == "200" ]] || {
    printf '4K feed API probe failed: status=%s\n' "$four_k_status" >&2
    exit 1
}
four_k_media_path="$(python3 - "$four_k_body" <<'PY'
import json
from pathlib import Path, PurePosixPath
import sys

feed = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
if feed.get("mediaBasePath") != "/resource-4k/":
    raise SystemExit("4K feed mediaBasePath is not isolated")
if feed.get("ladderProfile") != "uhd-fixed-6-v1":
    raise SystemExit("4K feed does not declare uhd-fixed-6-v1")
videos = feed.get("videos")
if not isinstance(videos, list) or len(videos) != 10:
    raise SystemExit("4K feed must contain ten videos")
expected = [700000, 1200000, 3000000, 5500000, 9000000, 14000000]
for video in videos:
    reps = video.get("representations")
    actual = [item.get("bandwidth") for item in reps
              if isinstance(item, dict)] if isinstance(reps, list) else []
    if actual != expected:
        raise SystemExit(f"4K feed ladder is not fixed: {video.get('id')} {actual}")
first_video = videos[0]
first_4k = next(rep for rep in first_video["representations"]
                if rep["resolution"] == "4k")
parent = PurePosixPath(first_video["mpdPath"]).parent
print("/resource-4k/" + str(parent / f"{first_4k['id']}.mp4"))
PY
)"
rm -f "$four_k_body"
trap - EXIT

four_k_range="$(mktemp)"
trap 'rm -f "$four_k_range"' EXIT
four_k_range_status="$(curl --silent --show-error --insecure --http1.1 \
    --connect-timeout 5 --max-time 10 --range 0-31 --output "$four_k_range" \
    --write-out '%{http_code}' "https://127.0.0.1:$port$four_k_media_path")"
[[ "$four_k_range_status" == "206" \
    && "$(wc -c < "$four_k_range" | tr -d ' ')" == "32" ]] || {
    printf '4K media Range probe failed: path=%s status=%s bytes=%s\n' \
        "$four_k_media_path" "$four_k_range_status" \
        "$(wc -c < "$four_k_range" | tr -d ' ')" >&2
    exit 1
}
rm -f "$four_k_range"
trap - EXIT

report_health="$(curl --silent --show-error --insecure --http1.1 \
    --connect-timeout 5 --max-time 10 \
    "https://127.0.0.1:$port/v1/xplayer/report/healthz")"
printf '%s' "$report_health" | grep -q '"status"[[:space:]]*:[[:space:]]*"ok"' || {
    printf 'report receiver HTTPS proxy health check failed\n' >&2
    exit 1
}

report_statistics="$(curl --silent --show-error --insecure --http1.1 \
    --connect-timeout 5 --max-time 15 \
    "https://127.0.0.1:$port/v1/xplayer/report/statistics")"
printf '%s' "$report_statistics" \
    | grep -q '"schemaVersion"[[:space:]]*:[[:space:]]*2' || {
        printf 'report statistics proxy did not return schema version 2\n' >&2
        exit 1
    }
printf '%s' "$report_statistics" \
    | grep -q '"switchPenalty"[[:space:]]*:' || {
        printf 'report statistics proxy omitted Reference QoE submetrics\n' >&2
        exit 1
    }

# A deliberately invalid report must reach the receiver and be rejected. A
# 404/5xx here would mean the Tengine route or loopback upstream is broken.
invalid_report_status="$(curl --silent --show-error --insecure --http1.1 \
    --connect-timeout 5 --max-time 10 \
    --header 'Content-Type: application/json' \
    --data '{}' --output /dev/null --write-out '%{http_code}' \
    "https://127.0.0.1:$port/v1/xplayer/report")"
[[ "$invalid_report_status" == "400" ]] || {
    printf 'report receiver HTTPS proxy rejected probe with HTTP %s (expected 400)\n' \
        "$invalid_report_status" >&2
    exit 1
}

internal_status="$(curl --silent --show-error --insecure --http1.1 \
    --connect-timeout 5 --max-time 10 --output /dev/null --write-out '%{http_code}' \
    "https://127.0.0.1:$port/resource/playlist.json")"
[[ "$internal_status" == "404" ]] || {
    printf 'internal playlist filename is externally visible: HTTP %s\n' "$internal_status" >&2
    exit 1
}
four_k_internal_status="$(curl --silent --show-error --insecure --http1.1 \
    --connect-timeout 5 --max-time 10 --output /dev/null --write-out '%{http_code}' \
    "https://127.0.0.1:$port/resource-4k/playlist.json")"
[[ "$four_k_internal_status" == "404" ]] || {
    printf 'internal 4K playlist filename is externally visible: HTTP %s\n' \
        "$four_k_internal_status" >&2
    exit 1
}

log_kib="$(du -sk "$root/logs" | awk '{print $1 + 0}')"
(( log_kib <= 393216 )) || {
    printf 'Tengine logs exceed the hard 384 MiB budget: %s KiB\n' "$log_kib" >&2
    exit 1
}

printf 'Tengine origin verified: UDP/%s quic_pid=%s + TCP/%s tcp_pid=%s release=%s\n' \
    "$port" "$quic_pid" "$port" "$tcp_pid" "$release"
printf 'libxquic.so: sha256=%s (Devbox binary only; runtime built on Aliyun)\n' \
    "$actual_xquic_sha"
printf 'bounded logs: %s KiB (hard verifier limit: 393216 KiB)\n' "$log_kib"
printf 'Feed paths: /v1/xplayer/feed and /v1/xplayer/feed-4k (HTTPS port %s)\n' "$port"
printf 'Report path: /v1/xplayer/report\n'
VERIFY
