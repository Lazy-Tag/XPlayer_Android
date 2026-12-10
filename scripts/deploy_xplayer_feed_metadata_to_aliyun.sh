#!/usr/bin/env bash

set -Eeuo pipefail

SOURCE_HOST="${SOURCE_HOST:-builder.invalid}"
TARGET_HOST="${TARGET_HOST:-media.invalid}"
SOURCE_ROOT="${SOURCE_ROOT:-/srv/src/xquic-mptack}"
SOURCE_PLAYLIST_FILE="${SOURCE_PLAYLIST_FILE:-$SOURCE_ROOT/exp/xplayer_playlist_fixed_bbb/playlist.json}"
REMOTE_ROOT="${REMOTE_ROOT:-/srv/xplayer-media}"

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

for host in "$SOURCE_HOST" "$TARGET_HOST"; do
    case "$host" in ""|*[!A-Za-z0-9_.@-]*) die "unsafe SSH host: $host" ;; esac
done
for path in "$SOURCE_ROOT" "$SOURCE_PLAYLIST_FILE" "$REMOTE_ROOT"; do
    [[ "$path" == /* && "$path" != "/" ]] || die "unsafe absolute path: $path"
    case "/$path/" in *"/../"*|*"/./"*) die "dot segment in path: $path" ;; esac
done
for tool in scp ssh shasum mktemp python3; do
    command -v "$tool" >/dev/null 2>&1 || die "missing command: $tool"
done

temporary="$(mktemp "${TMPDIR:-/tmp}/xplayer-feed.XXXXXX.json")"
trap 'rm -f "$temporary"' EXIT
source_file="$SOURCE_PLAYLIST_FILE"

# Pull one generated metadata file through the local coordinator. Devbox
# remains a compiler/media builder; no checkout or source tree reaches Aliyun.
scp -p -o ConnectTimeout=15 "$SOURCE_HOST:$source_file" "$temporary"

python3 - "$temporary" <<'PY'
import json
import sys
from pathlib import Path, PurePosixPath

path = Path(sys.argv[1])
if path.stat().st_size > 256 * 1024:
    raise SystemExit("feed exceeds the Android 256 KiB limit")
feed = json.loads(path.read_text(encoding="utf-8"))
if feed.get("schemaVersion") != 1:
    raise SystemExit("feed schemaVersion must be 1")
if feed.get("formatId") != "xplayer-avc-aac-segmentbase-2s-variable-ladder-v3":
    raise SystemExit("feed formatId is incompatible")
if feed.get("mediaBasePath") != "/resource/":
    raise SystemExit("feed mediaBasePath must be /resource/")
if feed.get("ladderProfile") != "bbb-fixed-6-v1":
    raise SystemExit("standard feed must declare bbb-fixed-6-v1")
if feed.get("audioRepresentation") != {
        "id": "a0_128k", "bandwidth": 128000, "codecs": "mp4a.40.2",
        "sampleRate": 48000, "channels": 2}:
    raise SystemExit("feed fixed AAC representation is missing or invalid")
videos = feed.get("videos")
if not isinstance(videos, list) or len(videos) != 10:
    raise SystemExit("feed must contain exactly ten videos")
ids = set()
expected_ladder = [300000, 750000, 1200000, 1850000, 2850000, 4300000]
for video in videos:
    video_id = video.get("id")
    expected = PurePosixPath("videos") / str(video_id) / "manifest.mpd"
    if not video_id or video_id in ids or PurePosixPath(str(video.get("mpdPath"))) != expected:
        raise SystemExit(f"invalid or duplicate feed item: {video_id}")
    representations = video.get("representations")
    bandwidths = [
        representation.get("bandwidth")
        for representation in representations
        if isinstance(representation, dict)
    ] if isinstance(representations, list) else []
    if bandwidths != expected_ladder:
        raise SystemExit(f"{video_id}: expected the fixed BBB six-rung ladder")
    ids.add(video_id)
PY

feed_sha="$(shasum -a 256 "$temporary" | awk '{print $1}')"
release_id="feed-$(date -u '+%Y%m%dT%H%M%SZ')-${feed_sha:0:12}"
incoming="$REMOTE_ROOT/.incoming/$release_id"
release="$REMOTE_ROOT/releases/$release_id"

ssh -o ConnectTimeout=15 "$TARGET_HOST" bash -s -- \
    "$REMOTE_ROOT" "$release_id" <<'PREPARE'
set -Eeuo pipefail
root="$1"; release_id="$2"
current="$(readlink -f "$root/current")"
incoming="$root/.incoming/$release_id"
release="$root/releases/$release_id"
case "$current" in "$root/releases/"*) ;; *) printf 'unsafe current target: %s\n' "$current" >&2; exit 1 ;; esac
[[ -d "$current/docroot/resource/videos" ]] || { printf 'current media release is invalid\n' >&2; exit 1; }
[[ ! -e "$incoming" && ! -e "$release" ]] || { printf 'release already exists\n' >&2; exit 1; }
mkdir -p "$root/.incoming" "$root/releases" "$incoming"
cp -al "$current/." "$incoming/"
PREPARE

if ! scp -p -o ConnectTimeout=15 "$temporary" \
    "$TARGET_HOST:$incoming/docroot/resource/.playlist.json.new"; then
    printf 'Inactive clone retained for diagnosis: %s:%s\n' "$TARGET_HOST" "$incoming" >&2
    exit 1
fi

ssh -o ConnectTimeout=15 "$TARGET_HOST" bash -s -- \
    "$REMOTE_ROOT" "$release_id" "$feed_sha" <<'PUBLISH'
set -Eeuo pipefail
root="$1"; release_id="$2"; expected_sha="$3"
incoming="$root/.incoming/$release_id"
release="$root/releases/$release_id"
candidate="$incoming/docroot/resource/.playlist.json.new"
printf '%s  %s\n' "$expected_sha" "$candidate" | sha256sum -c -
python3 - "$candidate" "$incoming/docroot/resource" <<'PY'
import json
import sys
from pathlib import Path

feed = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
resource = Path(sys.argv[2])
for video in feed["videos"]:
    manifest = resource / video["mpdPath"]
    if not manifest.is_file() or "<SegmentBase" not in manifest.read_text(encoding="utf-8"):
        raise SystemExit(f"feed references missing/incompatible MPD: {manifest}")
    audio = manifest.parent / "a0_128k.mp4"
    if not audio.is_file() or audio.stat().st_size <= 0:
        raise SystemExit(f"feed references missing fixed AAC media: {audio}")
PY
mv "$candidate" "$incoming/docroot/resource/playlist.json"
cat > "$incoming/FEED-METADATA.txt" <<EOF
feed_sha256=$expected_sha
feed_api_path=/v1/xplayer/feed
media_base_path=/resource/
devbox_source_uploaded=false
EOF
mv "$incoming" "$release"
temporary_link="$root/.current.$release_id"
ln -s "releases/$release_id" "$temporary_link"
mv -Tf "$temporary_link" "$root/current"
printf 'Published feed metadata release: %s\n' "$release"
PUBLISH

printf 'Feed deployed without copying Devbox source or re-uploading media.\n'
printf '  sha256=%s\n' "$feed_sha"
printf '  endpoint=/v1/xplayer/feed\n'
