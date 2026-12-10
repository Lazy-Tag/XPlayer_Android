#!/usr/bin/env bash

set -Eeuo pipefail

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
SOURCE_HOST="${SOURCE_HOST:-builder.invalid}"
SOURCE_ROOT="${SOURCE_ROOT:-/srv/src/xquic-mptack}"
SOURCE_CACHE="${SOURCE_CACHE:-$SOURCE_ROOT/exp/xplayer_source_cache}"
OUTPUT_DIR="${OUTPUT_DIR:-$SOURCE_ROOT/exp/xplayer_playlist_4k}"
ENCODE_JOBS="${ENCODE_JOBS:-2}"
ENCODE_THREADS="${ENCODE_THREADS:-4}"
DEVBOX_HTTP_PROXY="${DEVBOX_HTTP_PROXY:-}"
DEVBOX_HTTPS_PROXY="${DEVBOX_HTTPS_PROXY:-}"
DEVBOX_NO_PROXY="${DEVBOX_NO_PROXY:-}"
FORCE=0
VERIFY_ONLY=0

usage() {
    cat <<'EOF'
Install the pinned playlist builder into Devbox and build/verify the ten
fixed-six-rung 4K XPlayer DASH clips.

Usage:
  scripts/build_xplayer_playlist_on_devbox.sh [--force|--verify-only]

Environment overrides:
  SOURCE_HOST     SSH alias (default: builder.invalid)
  SOURCE_ROOT     xquic-mptack checkout on Devbox
  SOURCE_CACHE    persistent downloaded-source cache
  OUTPUT_DIR      generated playlist directory
  ENCODE_JOBS     concurrent representations (default: 2)
  ENCODE_THREADS  x264 threads per representation (default: 4)
  DEVBOX_HTTP_PROXY   optional HTTP proxy for the remote builder
  DEVBOX_HTTPS_PROXY  optional HTTPS proxy for the remote builder
  DEVBOX_NO_PROXY     optional proxy exclusions for the remote builder

Unset or empty values leave the remote environment in effect.

The source cache is intentionally retained between runs. The generated output
is <OUTPUT_DIR>/{playlist.json,ATTRIBUTION.md,videos/...}.
EOF
}

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

case "${1:-}" in
    "") ;;
    --force) FORCE=1 ;;
    --verify-only) VERIFY_ONLY=1 ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown option: $1" ;;
esac
[[ $# -le 1 ]] || die "too many arguments"
case "$SOURCE_HOST" in
    ""|*[!A-Za-z0-9_.@-]*) die "unsafe SSH host/alias: $SOURCE_HOST" ;;
esac
for path in "$SOURCE_ROOT" "$SOURCE_CACHE" "$OUTPUT_DIR"; do
    [[ "$path" == /* && "$path" != "/" ]] || die "unsafe remote path: $path"
    case "/$path/" in *"/../"*|*"/./"*) die "dot segment in remote path: $path" ;; esac
done
[[ "$ENCODE_JOBS" =~ ^[1-9][0-9]*$ ]] || die "ENCODE_JOBS must be positive"
[[ "$ENCODE_THREADS" =~ ^[1-9][0-9]*$ ]] || die "ENCODE_THREADS must be positive"
for proxy_value in "$DEVBOX_HTTP_PROXY" "$DEVBOX_HTTPS_PROXY" \
    "$DEVBOX_NO_PROXY"; do
    [[ ! "$proxy_value" =~ [[:space:]] ]] \
        || die "Devbox proxy values must not contain whitespace"
done

builder="$SCRIPT_DIR/build_xplayer_video_playlist.py"
catalog="$SCRIPT_DIR/catalog/xplayer_playlist_4k.json"
[[ -s "$builder" && -s "$catalog" ]] || die "builder or playlist catalog is missing"
for tool in ssh scp; do
    command -v "$tool" >/dev/null 2>&1 || die "missing command: $tool"
done

remote_tools="$SOURCE_ROOT/exp/xplayer_playlist_tools"
printf 'Checking Devbox build prerequisites ...\n'
ssh -o ConnectTimeout=15 "$SOURCE_HOST" bash -s -- "$SOURCE_ROOT" <<'CHECK'
set -Eeuo pipefail
root="$1"
[[ -d "$root" && -w "$root/exp" ]] || {
    printf 'missing/writable exp directory: %s/exp\n' "$root" >&2
    exit 1
}
for tool in python3 curl ffmpeg ffprobe; do
    command -v "$tool" >/dev/null 2>&1 || {
        printf 'missing Devbox command: %s\n' "$tool" >&2
        exit 1
    }
done
ffmpeg -hide_banner -encoders 2>/dev/null | grep 'libx264' >/dev/null || {
    printf 'Devbox ffmpeg does not provide libx264\n' >&2
    exit 1
}
CHECK

ssh -o ConnectTimeout=15 "$SOURCE_HOST" mkdir -p "$remote_tools"
scp -p -o ConnectTimeout=15 "$builder" "$catalog" "$SOURCE_HOST:$remote_tools/"

remote_command=(env)
if [[ -n "$DEVBOX_HTTP_PROXY" ]]; then
    remote_command+=("http_proxy=$DEVBOX_HTTP_PROXY"
                     "HTTP_PROXY=$DEVBOX_HTTP_PROXY")
fi
if [[ -n "$DEVBOX_HTTPS_PROXY" ]]; then
    remote_command+=("https_proxy=$DEVBOX_HTTPS_PROXY"
                     "HTTPS_PROXY=$DEVBOX_HTTPS_PROXY")
fi
if [[ -n "$DEVBOX_NO_PROXY" ]]; then
    remote_command+=("no_proxy=$DEVBOX_NO_PROXY"
                     "NO_PROXY=$DEVBOX_NO_PROXY")
fi
remote_command+=(
    python3 "$remote_tools/build_xplayer_video_playlist.py"
    --catalog "$remote_tools/xplayer_playlist_4k.json"
    --output "$OUTPUT_DIR"
    --source-cache "$SOURCE_CACHE"
    --jobs "$ENCODE_JOBS"
    --threads "$ENCODE_THREADS"
)
[[ $FORCE -eq 0 ]] || remote_command+=(--force)
[[ $VERIFY_ONLY -eq 0 ]] || remote_command+=(--verify-only)

printf 'Building playlist on %s (output=%s) ...\n' "$SOURCE_HOST" "$OUTPUT_DIR"
ssh -o ServerAliveInterval=30 -o ServerAliveCountMax=10 "$SOURCE_HOST" \
    "${remote_command[@]}"

printf '\nDevbox playlist is ready: %s:%s\n' "$SOURCE_HOST" "$OUTPUT_DIR"
printf 'Copy the generated bundle locally, then publish it with '\
'scripts/deploy_xplayer_media_to_aliyun.sh.\n'
