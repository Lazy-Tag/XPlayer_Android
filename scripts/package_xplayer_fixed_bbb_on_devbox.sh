#!/usr/bin/env bash

set -Eeuo pipefail

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
SOURCE_HOST="${SOURCE_HOST:-builder.invalid}"
SOURCE_ROOT="${SOURCE_ROOT:-/srv/src/xquic-mptack}"
FIXED_ROOT="${FIXED_ROOT:-$SOURCE_ROOT/exp/video_resources/fixed-bbb}"
AUDIO_ROOT="${AUDIO_ROOT:-$SOURCE_ROOT/exp/video_resources/1080p}"
OUTPUT_DIR="${OUTPUT_DIR:-$SOURCE_ROOT/exp/xplayer_playlist_fixed_bbb}"

usage() {
    cat <<'EOF'
Package the existing Devbox fixed-BBB video units and matching AAC units into
the standard ten-video server bundle. Video is not re-encoded or downloaded.

Usage:
  scripts/package_xplayer_fixed_bbb_on_devbox.sh

Environment overrides:
  SOURCE_HOST  SSH alias (default: builder.invalid)
  SOURCE_ROOT  Devbox xquic-mptack checkout
  FIXED_ROOT   existing fixed-bbb video-unit root
  AUDIO_ROOT   existing 1080p A/V-unit root used for AAC
  OUTPUT_DIR   new output directory; it must not already exist

The checked-in standard catalog supplies the ordered ten-video metadata. The
script copies only its small JSON and the packager to Devbox exp/tools; it does
not upload any source tree or media to Aliyun.
EOF
}

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

case "${1:-}" in
    "") ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown argument: $1" ;;
esac
[[ $# -le 1 ]] || die "too many arguments"
case "$SOURCE_HOST" in
    ""|*[!A-Za-z0-9_.@-]*) die "unsafe SSH host: $SOURCE_HOST" ;;
esac
for path in "$SOURCE_ROOT" "$FIXED_ROOT" "$AUDIO_ROOT" "$OUTPUT_DIR"; do
    [[ "$path" == /* && "$path" != "/" ]] || die "unsafe remote path: $path"
    case "/$path/" in *"/../"*|*"/./"*) die "dot segment in path: $path" ;; esac
done
for tool in ssh scp; do
    command -v "$tool" >/dev/null 2>&1 || die "missing command: $tool"
done

packager="$SCRIPT_DIR/package_xplayer_fixed_bbb_playlist.py"
catalog="$SCRIPT_DIR/catalog/xplayer_playlist.json"
[[ -s "$packager" && -s "$catalog" ]] || die "packager or standard catalog is missing"

remote_tools="$SOURCE_ROOT/exp/xplayer_playlist_tools"
ssh -o ConnectTimeout=15 "$SOURCE_HOST" bash -s -- \
    "$SOURCE_ROOT" "$FIXED_ROOT" "$AUDIO_ROOT" "$OUTPUT_DIR" "$remote_tools" <<'CHECK'
set -Eeuo pipefail
root="$1"; fixed="$2"; audio="$3"; output="$4"; tools="$5"
command -v python3 >/dev/null || { printf 'python3 is required\n' >&2; exit 1; }
[[ -d "$root/exp" && -w "$root/exp" ]] || {
    printf 'Devbox exp directory is unavailable: %s/exp\n' "$root" >&2; exit 1;
}
[[ -d "$fixed" && -d "$audio" ]] || {
    printf 'fixed/audio resource roots are missing\n' >&2; exit 1;
}
[[ ! -e "$output" ]] || {
    printf 'output already exists: %s\n' "$output" >&2; exit 1;
}
mkdir -p "$tools"
CHECK

scp -p -o ConnectTimeout=15 "$packager" "$catalog" \
    "$SOURCE_HOST:$remote_tools/"

ssh -o ServerAliveInterval=30 -o ServerAliveCountMax=10 "$SOURCE_HOST" \
    python3 "$remote_tools/package_xplayer_fixed_bbb_playlist.py" \
    --metadata-playlist "$remote_tools/xplayer_playlist.json" \
    --fixed-root "$FIXED_ROOT" \
    --audio-root "$AUDIO_ROOT" \
    --output "$OUTPUT_DIR"

printf 'Fixed-BBB bundle ready: %s:%s\n' "$SOURCE_HOST" "$OUTPUT_DIR"
printf 'Deploy with: scripts/deploy_xplayer_server_to_aliyun.sh\n'
