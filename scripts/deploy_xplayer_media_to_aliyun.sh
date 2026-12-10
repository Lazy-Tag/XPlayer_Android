#!/usr/bin/env bash

set -Eeuo pipefail

TARGET_HOST="${TARGET_HOST:-media.invalid}"
REMOTE_ROOT="${REMOTE_ROOT:-/srv/xplayer-4k-media}"
LOCAL_PLAYLIST_DIR="${LOCAL_PLAYLIST_DIR:-}"
DRY_RUN=0

usage() {
    cat <<'EOF'
Publish the locally generated 4K XPlayer bundle to an isolated Aliyun root.

Usage:
  LOCAL_PLAYLIST_DIR=/absolute/path/to/output \
    scripts/deploy_xplayer_media_to_aliyun.sh [--dry-run]

The existing /srv/xplayer-media/current/docroot/resource tree and
/v1/xplayer/feed are never modified. The generated bundle is published as an
immutable release below /srv/xplayer-4k-media and exposed separately
by Tengine as /v1/xplayer/feed-4k and /resource-4k/.

Only generated playlist/MPD/MP4/attribution files are uploaded. Devbox source,
source movies, private keys, binaries, and the ordinary media release are not
copied or removed.
EOF
}

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

case "${1:-}" in
    "") ;;
    --dry-run) DRY_RUN=1 ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown option: $1" ;;
esac
[[ $# -le 1 ]] || die "too many arguments"

[[ -n "$LOCAL_PLAYLIST_DIR" && "$LOCAL_PLAYLIST_DIR" == /* \
    && "$LOCAL_PLAYLIST_DIR" != "/" ]] \
    || die "LOCAL_PLAYLIST_DIR must be an absolute non-root path"
[[ "$REMOTE_ROOT" == /* && "$REMOTE_ROOT" != "/" ]] \
    || die "REMOTE_ROOT must be an absolute non-root path"
case "/$REMOTE_ROOT/" in *"/../"*|*"/./"*) die "unsafe REMOTE_ROOT" ;; esac
case "$TARGET_HOST" in
    ""|*[!A-Za-z0-9_.@-]*) die "unsafe SSH host/alias: $TARGET_HOST" ;;
esac

for tool in ssh scp python3 shasum find sort awk mktemp date du; do
    command -v "$tool" >/dev/null 2>&1 || die "missing local command: $tool"
done
[[ -d "$LOCAL_PLAYLIST_DIR" ]] || die "missing media directory: $LOCAL_PLAYLIST_DIR"

python3 - "$LOCAL_PLAYLIST_DIR" <<'PY'
import json
from pathlib import Path, PurePosixPath
import sys

root = Path(sys.argv[1])
feed_path = root / "playlist.json"
if not feed_path.is_file() or not 0 < feed_path.stat().st_size <= 256 * 1024:
    raise SystemExit("playlist.json is missing or exceeds 256 KiB")
feed = json.loads(feed_path.read_text(encoding="utf-8"))
if feed.get("schemaVersion") != 1:
    raise SystemExit("playlist schemaVersion must be 1")
if feed.get("formatId") != "xplayer-avc-aac-segmentbase-2s-variable-ladder-v3":
    raise SystemExit("playlist formatId is incompatible")
if feed.get("mediaBasePath") != "/resource-4k/":
    raise SystemExit("4K playlist mediaBasePath must be /resource-4k/")
if feed.get("ladderProfile") != "uhd-fixed-6-v1":
    raise SystemExit("4K playlist must declare uhd-fixed-6-v1")
if (feed.get("durationSec"), feed.get("segmentDurationSec"),
        feed.get("chunkCount")) != (30, 2, 15):
    raise SystemExit("playlist timeline must be 30s / 2s / 15 chunks")
if feed.get("audioRepresentation") != {
        "id": "a0_128k", "bandwidth": 128000, "codecs": "mp4a.40.2",
        "sampleRate": 48000, "channels": 2}:
    raise SystemExit("fixed AAC representation is missing or invalid")

videos = feed.get("videos")
if not isinstance(videos, list) or len(videos) != 10:
    raise SystemExit("playlist must contain exactly ten videos")
known_ids = set()
known_sources = set()
expected_ladder = [
    ("v0_360p_700k", "360p", 700000, "avc1.4D401E", 640, 360),
    ("v1_480p_1200k", "480p", 1200000, "avc1.4D401F", 854, 480),
    ("v2_720p_3000k", "720p", 3000000, "avc1.4D401F", 1280, 720),
    ("v3_1080p_5500k", "1080p", 5500000, "avc1.4D4028", 1920, 1080),
    ("v4_2k_9000k", "2k", 9000000, "avc1.4D4032", 2560, 1440),
    ("v5_4k_14000k", "4k", 14000000, "avc1.4D4033", 3840, 2160),
]
for video in videos:
    video_id = video.get("id") if isinstance(video, dict) else None
    expected = PurePosixPath("videos") / str(video_id) / "manifest.mpd"
    source_url = video.get("sourceUrl") if isinstance(video, dict) else None
    if (not isinstance(video_id, str) or video_id in known_ids
            or PurePosixPath(str(video.get("mpdPath"))) != expected):
        raise SystemExit(f"invalid/duplicate video entry: {video_id}")
    if not isinstance(source_url, str) or source_url in known_sources:
        raise SystemExit(f"{video_id}: source movie must be distinct")
    known_ids.add(video_id)
    known_sources.add(source_url)
    reps = video.get("representations")
    actual_ladder = [
        (rep.get("id"), rep.get("resolution"), rep.get("bandwidth"),
         rep.get("codecs"), rep.get("width"), rep.get("height"))
        for rep in reps if isinstance(rep, dict)
    ] if isinstance(reps, list) else []
    if actual_ladder != expected_ladder:
        raise SystemExit(f"{video_id}: 4K ladder is not the fixed six-rung profile")
    manifest = root / expected
    if not manifest.is_file() or "<SegmentBase" not in manifest.read_text(
            encoding="utf-8"):
        raise SystemExit(f"missing SegmentBase MPD: {manifest}")
    expected_files = {f"{rep['id']}.mp4" for rep in reps}
    expected_files.add("a0_128k.mp4")
    actual_files = {item.name for item in manifest.parent.glob("*.mp4")}
    if actual_files != expected_files:
        raise SystemExit(f"{video_id}: media files do not match feed ladder")
    if any((manifest.parent / name).stat().st_size <= 0 for name in actual_files):
        raise SystemExit(f"{video_id}: empty media file")
if not (root / "ATTRIBUTION.md").is_file():
    raise SystemExit("ATTRIBUTION.md is missing")
print(f"Validated isolated 4K media videos={len(videos)}")
PY

temp_dir="$(mktemp -d "${TMPDIR:-/tmp}/xplayer-4k-deploy.XXXXXX")"
checksums="$temp_dir/SHA256SUMS"
cleanup() {
    local status=$?
    trap - EXIT
    rm -f "$checksums"
    rmdir "$temp_dir" 2>/dev/null || true
    exit "$status"
}
trap cleanup EXIT

(
    cd "$LOCAL_PLAYLIST_DIR"
    find . -type f -print0 | LC_ALL=C sort -z | xargs -0 shasum -a 256 \
        | awk '{sub(/^\.\//, "", $2); print $1 "  " $2}'
) >"$checksums"

payload_hash="$(shasum -a 256 "$checksums" | awk '{print $1}')"
release_id="4k-$(date -u '+%Y%m%dT%H%M%SZ')-${payload_hash:0:12}"
incoming="$REMOTE_ROOT/.incoming/$release_id"
payload_kib="$(du -sk "$LOCAL_PLAYLIST_DIR" | awk '{print $1}')"

printf 'Local 4K media : %s\n' "$LOCAL_PLAYLIST_DIR"
printf 'Aliyun root    : %s:%s\n' "$TARGET_HOST" "$REMOTE_ROOT"
printf 'Payload        : %s KiB, %s files\n' \
    "$payload_kib" "$(wc -l <"$checksums" | tr -d ' ')"
printf 'Release        : %s\n' "$release_id"

ssh -o ConnectTimeout=15 "$TARGET_HOST" bash -s -- \
    "$REMOTE_ROOT" "$release_id" "$payload_kib" "$DRY_RUN" <<'REMOTE_PREPARE'
set -Eeuo pipefail
root="$1"; release_id="$2"; payload_kib="$3"; dry_run="$4"
parent="$(dirname "$root")"
[[ -d "$parent" && -w "$parent" ]] \
    || { printf '4K media parent is not writable: %s\n' "$parent" >&2; exit 1; }
available_kib="$(df -Pk "$parent" | awk 'NR==2 {print $4}')"
required_kib=$((payload_kib + 262144))
[[ "$available_kib" -ge "$required_kib" ]] || {
    printf 'insufficient disk: available=%sKiB required=%sKiB\n' \
        "$available_kib" "$required_kib" >&2
    exit 1
}
if [[ "$dry_run" == "1" ]]; then
    printf 'Dry-run target check passed: available=%sKiB\n' "$available_kib"
    exit 0
fi
incoming="$root/.incoming/$release_id"
release="$root/releases/$release_id"
[[ ! -e "$incoming" && ! -e "$release" ]] \
    || { printf '4K release already exists: %s\n' "$release_id" >&2; exit 1; }
mkdir -p "$incoming/payload" "$root/.incoming" "$root/releases"
REMOTE_PREPARE

if [[ "$DRY_RUN" == "1" ]]; then
    printf 'Dry-run passed; no remote files changed.\n'
    exit 0
fi

scp -p -r -o ConnectTimeout=15 "$LOCAL_PLAYLIST_DIR/." \
    "$TARGET_HOST:$incoming/payload/"
scp -p -o ConnectTimeout=15 "$checksums" \
    "$TARGET_HOST:$incoming/SHA256SUMS"

ssh -o ConnectTimeout=15 "$TARGET_HOST" bash -s -- \
    "$REMOTE_ROOT" "$release_id" <<'REMOTE_PUBLISH'
set -Eeuo pipefail
root="$1"; release_id="$2"
incoming="$root/.incoming/$release_id"
release="$root/releases/$release_id"
cd "$incoming/payload"
sha256sum --check --strict ../SHA256SUMS
cd "$incoming"
mv payload "$release"
rm -f "$incoming/SHA256SUMS"
rmdir "$incoming"
temporary_link="$root/.current.$release_id"
ln -s "releases/$release_id" "$temporary_link"
mv -Tf "$temporary_link" "$root/current"
test -r "$root/current/playlist.json"
test -d "$root/current/videos"
printf 'Published isolated 4K release: %s\n' "$release"
REMOTE_PUBLISH

printf '\n4K media deployment completed; the ordinary media release was untouched.\n'
printf 'Feed after Tengine route deployment: /v1/xplayer/feed-4k\n'
printf 'Media namespace: /resource-4k/videos/<id>/manifest.mpd\n'
