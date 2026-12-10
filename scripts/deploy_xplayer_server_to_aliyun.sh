#!/usr/bin/env bash

set -Eeuo pipefail

# Both names are local ~/.ssh/config aliases. scp -3 keeps credentials on the
# local machine instead of assuming Devbox can itself resolve/login to Aliyun.
SOURCE_HOST="${SOURCE_HOST:-builder.invalid}"
TARGET_HOST="${TARGET_HOST:-media.invalid}"
SOURCE_ROOT="${SOURCE_ROOT:-/srv/src/xquic-mptack}"
SOURCE_PLAYLIST_DIR="${SOURCE_PLAYLIST_DIR:-$SOURCE_ROOT/exp/xplayer_playlist_fixed_bbb}"
REMOTE_ROOT="${REMOTE_ROOT:-/srv/xplayer-media}"
DRY_RUN=0

usage() {
    cat <<'EOF'
Upload demo_server and the ten-item, fixed-BBB XPlayer playlist from Devbox to
Aliyun. Run this script on the machine whose SSH config contains both aliases.

Usage:
  scripts/deploy_xplayer_server_to_aliyun.sh [--dry-run]

Environment overrides:
  SOURCE_HOST   Source SSH alias (default: builder.invalid)
  TARGET_HOST   Target SSH alias (default: media.invalid)
  SOURCE_ROOT   Devbox checkout (default:
                /srv/src/xquic-mptack)
  SOURCE_PLAYLIST_DIR
                generated media bundle (default:
                <SOURCE_ROOT>/exp/xplayer_playlist_fixed_bbb)
  REMOTE_ROOT   Aliyun deployment root (default:
                /srv/xplayer-media)

The script uploads generated media only (never the Devbox source tree):
  <SOURCE_ROOT>/build/demo/demo_server
  <SOURCE_PLAYLIST_DIR>/

Generate/verify the media first with:
  scripts/build_xplayer_playlist_on_devbox.sh

It publishes an immutable release and atomically updates:
  <REMOTE_ROOT>/current -> releases/<release-id>

Certificates are not copied and no service is restarted. Keep server.key and
server.crt in <REMOTE_ROOT>/runtime. If the uploaded binary needs
libevent-2.1.so.7, the script installs Ubuntu's libevent-2.1-7 runtime package
with sudo before continuing. An interactive run can prompt for the Aliyun sudo
password; a non-interactive run requires passwordless sudo.
EOF
}

die() {
    printf 'ERROR: %s\n' "$*" >&2
    exit 1
}

validate_host() {
    case "$1" in
        ""|*[!A-Za-z0-9_.@-]*) die "unsafe SSH host/alias: $1" ;;
    esac
}

validate_path() {
    local path="$1"
    local label="$2"
    [[ "$path" == /* && "$path" != "/" ]] \
        || die "$label must be an absolute path other than /: $path"
    case "/$path/" in
        *"/../"*|*"/./"*) die "$label contains . or ..: $path" ;;
    esac
    case "$path" in
        *[!A-Za-z0-9_./-]*) die "$label contains unsupported characters: $path" ;;
    esac
}

local_sha256() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    else
        openssl dgst -sha256 "$1" | awk '{print $NF}'
    fi
}

case "${1:-}" in
    "") ;;
    --dry-run) DRY_RUN=1 ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown option: $1 (use --help)" ;;
esac
[[ $# -le 1 ]] || die "too many arguments (use --help)"

validate_host "$SOURCE_HOST"
validate_host "$TARGET_HOST"
validate_path "$SOURCE_ROOT" "SOURCE_ROOT"
validate_path "$SOURCE_PLAYLIST_DIR" "SOURCE_PLAYLIST_DIR"
validate_path "$REMOTE_ROOT" "REMOTE_ROOT"
[[ "$SOURCE_HOST" != "$TARGET_HOST" ]] || die "source and target must differ"

for tool in ssh scp awk grep sed wc mktemp date; do
    command -v "$tool" >/dev/null 2>&1 || die "missing local command: $tool"
done
if ! command -v sha256sum >/dev/null 2>&1 \
    && ! command -v shasum >/dev/null 2>&1 \
    && ! command -v openssl >/dev/null 2>&1; then
    die "need sha256sum, shasum, or openssl locally"
fi

temp_dir="$(mktemp -d "${TMPDIR:-/tmp}/xplayer-deploy.XXXXXX")"
checksums="$temp_dir/SHA256SUMS"
remote_incoming=""
remote_created=0

cleanup() {
    local status=$?
    trap - EXIT
    rm -f "$checksums"
    rmdir "$temp_dir" 2>/dev/null || true
    if [[ $status -ne 0 && $remote_created -eq 1 ]]; then
        printf 'Inactive partial release retained at %s:%s\n' \
            "$TARGET_HOST" "$remote_incoming" >&2
    fi
    exit "$status"
}
trap cleanup EXIT

printf 'Checking Devbox payload at %s:%s ...\n' "$SOURCE_HOST" "$SOURCE_ROOT"

# Output is already in sha256sum -c format for the layout produced by scp.
ssh -o ConnectTimeout=15 "$SOURCE_HOST" \
    bash -s -- "$SOURCE_ROOT" "$SOURCE_PLAYLIST_DIR" >"$checksums" <<'DEVBOX_CHECK'
set -Eeuo pipefail

root="$1"
playlist="$2"
server="$root/build/demo/demo_server"

[[ -x "$server" && -s "$server" ]] \
    || { printf 'missing executable: %s\n' "$server" >&2; exit 1; }
[[ -s "$playlist/playlist.json" ]] \
    || { printf 'missing playlist: %s/playlist.json\n' "$playlist" >&2; exit 1; }

for tool in file ldd sha256sum find sort python3; do
    command -v "$tool" >/dev/null 2>&1 \
        || { printf 'missing Devbox command: %s\n' "$tool" >&2; exit 1; }
done

server_file="$(file -Lb "$server")"
printf 'Source server: %s\n' "$server_file" >&2
case "$server_file" in
    *ELF*) ;;
    *) printf 'demo_server is not a Linux ELF executable\n' >&2; exit 1 ;;
esac

ldd_output="$(ldd "$server" 2>&1 || true)"
printf '%s\n' "$ldd_output" >&2
if printf '%s\n' "$ldd_output" | grep -q 'not found'; then
    printf 'demo_server has unresolved dependencies on Devbox\n' >&2
    exit 1
fi

python3 - "$playlist" <<'PY'
import json
from pathlib import Path, PurePosixPath
import sys

root = Path(sys.argv[1])
catalog = json.loads((root / "playlist.json").read_text(encoding="utf-8"))
if catalog.get("schemaVersion") != 1:
    raise SystemExit("playlist schemaVersion must be 1")
if catalog.get("formatId") != "xplayer-avc-aac-segmentbase-2s-variable-ladder-v3":
    raise SystemExit("playlist formatId is incompatible")
if (catalog.get("durationSec"), catalog.get("segmentDurationSec"),
        catalog.get("chunkCount")) != (30, 2, 15):
    raise SystemExit("playlist must contain 15 exact two-second chunks")
audio = catalog.get("audioRepresentation")
if audio != {
        "id": "a0_128k", "bandwidth": 128000, "codecs": "mp4a.40.2",
        "sampleRate": 48000, "channels": 2}:
    raise SystemExit("playlist fixed AAC representation is missing or invalid")
videos = catalog.get("videos")
if not isinstance(videos, list) or len(videos) != 10:
    raise SystemExit("playlist must contain exactly ten videos")
resolution_contracts = {
    "180p": (320, 180),
    "360p": (640, 360),
    "432p": (768, 432),
    "576p": (1024, 576),
    "720p": (1280, 720),
}
expected_ladder = [
    ("v0", "180p", 300000, "avc1.4D4028", 320, 180),
    ("v1", "360p", 750000, "avc1.4D4028", 640, 360),
    ("v2", "432p", 1200000, "avc1.4D4028", 768, 432),
    ("v3", "576p", 1850000, "avc1.4D4028", 1024, 576),
    ("v4", "720p", 2850000, "avc1.4D4028", 1280, 720),
    ("v5", "720p", 4300000, "avc1.4D4028", 1280, 720),
]
if catalog.get("ladderProfile") != "bbb-fixed-6-v1":
    raise SystemExit("standard playlist must declare bbb-fixed-6-v1")
for video in videos:
    video_id = video.get("id")
    mpd_path = video.get("mpdPath")
    expected = PurePosixPath("videos") / str(video_id) / "manifest.mpd"
    if PurePosixPath(str(mpd_path)) != expected:
        raise SystemExit(f"unsafe/unexpected MPD path for {video_id}: {mpd_path}")
    mpd = root / expected
    if not mpd.is_file() or "<SegmentBase" not in mpd.read_text(encoding="utf-8"):
        raise SystemExit(f"missing SegmentBase MPD: {mpd}")
    representations = video.get("representations")
    if not isinstance(representations, list) or len(representations) != 6:
        raise SystemExit(f"{video_id} must contain the six fixed BBB representations")
    representation_ids = []
    previous_bandwidth = 0
    previous_pixels = 0
    for representation, expected_rep in zip(representations, expected_ladder):
        if not isinstance(representation, dict):
            raise SystemExit(f"invalid representation in {video_id}")
        rep_id = representation.get("id")
        resolution = representation.get("resolution")
        contract = resolution_contracts.get(resolution)
        actual = (representation.get("width"), representation.get("height"))
        bandwidth = representation.get("bandwidth")
        if (not isinstance(rep_id, str) or rep_id in representation_ids
                or contract is None
                or actual != contract or not isinstance(bandwidth, int)
                or bandwidth <= previous_bandwidth
                or contract[0] * contract[1] < previous_pixels
                or (rep_id, resolution, bandwidth, representation.get("codecs"),
                    representation.get("width"), representation.get("height"))
                   != expected_rep):
            raise SystemExit(f"invalid fixed BBB ladder in {video_id}")
        representation_ids.append(rep_id)
        previous_bandwidth = bandwidth
        previous_pixels = contract[0] * contract[1]
    media = sorted(mpd.parent.glob("*.mp4"))
    expected_media = sorted(
        [mpd.parent / f"{rep_id}.mp4" for rep_id in representation_ids]
        + [mpd.parent / f"{audio['id']}.mp4"]
    )
    if media != expected_media or any(item.stat().st_size <= 0 for item in media):
        raise SystemExit(
            f"{video_id} media files do not match its ladder plus fixed AAC audio"
        )
print(f"Validated playlist videos={len(videos)}", file=sys.stderr)
PY

cd "$playlist"
sha256sum "$server" | awk '{print $1 "  demo_server"}'
find -L . -type f -print0 \
    | LC_ALL=C sort -z \
    | xargs -0 sha256sum \
    | awk '{sub(/^\.\//, "", $2); print $1 "  xplayer_playlist/" $2}'
DEVBOX_CHECK

grep -q '  demo_server$' "$checksums" || die "source checksum lacks demo_server"
grep -q '  xplayer_playlist/playlist.json$' "$checksums" \
    || die "source checksum lacks playlist.json"
grep -q '  xplayer_playlist/videos/.*/manifest.mpd$' "$checksums" \
    || die "source checksum lacks video manifests"
grep -q '  xplayer_playlist/videos/.*\.mp4$' "$checksums" \
    || die "source checksum contains no MP4"

source_commit="$(ssh -o ConnectTimeout=15 "$SOURCE_HOST" \
    git -C "$SOURCE_ROOT" rev-parse --short=12 HEAD)"
case "$source_commit" in
    *[!A-Fa-f0-9]*) die "unexpected source commit: $source_commit" ;;
esac

payload_hash="$(local_sha256 "$checksums")"
release_id="${source_commit}-$(date -u '+%Y%m%dT%H%M%SZ')-${payload_hash:0:12}"
remote_incoming="$REMOTE_ROOT/.incoming/$release_id"
remote_release="$REMOTE_ROOT/releases/$release_id"
file_count="$(wc -l <"$checksums" | awk '{print $1}')"

printf 'Source commit : %s\n' "$source_commit"
printf 'Payload files : %s\n' "$file_count"
printf 'Release       : %s\n' "$release_id"

printf 'Checking Aliyun target %s:%s ...\n' "$TARGET_HOST" "$REMOTE_ROOT"
ssh -o ConnectTimeout=15 "$TARGET_HOST" \
    bash -s -- "$REMOTE_ROOT" "$DRY_RUN" <<'ALIYUN_CHECK'
set -Eeuo pipefail

root="$1"
dry_run="$2"
for tool in file ldd ldconfig sha256sum uname df; do
    command -v "$tool" >/dev/null 2>&1 \
        || { printf 'missing Aliyun command: %s\n' "$tool" >&2; exit 1; }
done
printf 'Target kernel: '
uname -srm
if ! ldconfig -p 2>/dev/null \
        | grep -F 'libevent-2.1.so.7' >/dev/null; then
    if [[ "$dry_run" == "1" ]]; then
        printf 'Dry-run: deployment will install libevent-2.1-7 with sudo.\n'
    fi
fi
if [[ -e "$root" ]]; then
    [[ -d "$root" && -w "$root" ]] \
        || { printf 'not a writable directory: %s\n' "$root" >&2; exit 1; }
    disk_path="$root"
else
    parent="$(dirname "$root")"
    [[ -d "$parent" && -w "$parent" ]] \
        || { printf 'cannot create deployment under: %s\n' "$parent" >&2; exit 1; }
    disk_path="$parent"
fi
df -h "$disk_path" | tail -n 1
[[ "$dry_run" == "0" ]] || printf 'Dry-run: target was not modified.\n'
ALIYUN_CHECK

if [[ $DRY_RUN -eq 1 ]]; then
    printf '\nDry-run passed. Planned source files:\n'
    sed 's/^[0-9a-f]*  /  /' "$checksums"
    printf '\nNo remote files were changed.\n'
    exit 0
fi

if ! ssh -o ConnectTimeout=15 "$TARGET_HOST" \
        "ldconfig -p 2>/dev/null | grep -F 'libevent-2.1.so.7' >/dev/null"; then
    printf 'Installing missing Aliyun runtime package: libevent-2.1-7\n'
    if [[ -t 0 ]]; then
        ssh -t -o ConnectTimeout=15 "$TARGET_HOST" \
            'sudo apt-get install -y --no-install-recommends libevent-2.1-7'
    else
        ssh -o ConnectTimeout=15 "$TARGET_HOST" \
            'sudo -n apt-get install -y --no-install-recommends libevent-2.1-7' \
            || die "libevent install needs an interactive terminal or passwordless sudo"
    fi
    ssh -o ConnectTimeout=15 "$TARGET_HOST" \
        "ldconfig -p 2>/dev/null | grep -F 'libevent-2.1.so.7' >/dev/null" \
        || die "libevent-2.1-7 was installed but libevent-2.1.so.7 is unavailable"
fi

ssh -o ConnectTimeout=15 "$TARGET_HOST" \
    bash -s -- "$REMOTE_ROOT" "$release_id" <<'ALIYUN_PREPARE'
set -Eeuo pipefail
root="$1"
release_id="$2"
incoming="$root/.incoming/$release_id"
release="$root/releases/$release_id"
mkdir -p "$root/.incoming" "$root/releases" "$root/runtime" "$root/logs"
[[ ! -e "$incoming" && ! -e "$release" ]] \
    || { printf 'release already exists: %s\n' "$release_id" >&2; exit 1; }
mkdir "$incoming"
mkdir "$incoming/xplayer_playlist"
ALIYUN_PREPARE
remote_created=1

printf 'Uploading demo_server via local scp -3 ...\n'
scp -3 -p -o ConnectTimeout=15 \
    "$SOURCE_HOST:$SOURCE_ROOT/build/demo/demo_server" \
    "$TARGET_HOST:$remote_incoming/demo_server"

# Fail before the large video upload if Aliyun cannot load this Linux binary.
ssh -o ConnectTimeout=15 "$TARGET_HOST" \
    bash -s -- "$remote_incoming/demo_server" <<'ALIYUN_BINARY_CHECK'
set -Eeuo pipefail
server="$1"
chmod 0755 "$server"
file -L "$server"
ldd_output="$(ldd "$server" 2>&1 || true)"
printf '%s\n' "$ldd_output"
if printf '%s\n' "$ldd_output" | grep -q 'not found'; then
    printf 'demo_server has unresolved dependencies on Aliyun\n' >&2
    exit 1
fi
usage_output="$("$server" -h 2>&1 || true)"
printf '%s\n' "$usage_output" | grep -q 'Usage: demo_server' \
    || { printf 'demo_server loader smoke test failed\n' >&2; exit 1; }
ALIYUN_BINARY_CHECK

printf 'Uploading the generated fixed-BBB playlist ...\n'
scp -3 -p -r -o ConnectTimeout=15 \
    "$SOURCE_HOST:$SOURCE_PLAYLIST_DIR/." \
    "$TARGET_HOST:$remote_incoming/xplayer_playlist/"
scp -p -o ConnectTimeout=15 "$checksums" \
    "$TARGET_HOST:$remote_incoming/SHA256SUMS"

ssh -o ConnectTimeout=15 "$TARGET_HOST" \
    bash -s -- "$REMOTE_ROOT" "$release_id" <<'ALIYUN_PUBLISH'
set -Eeuo pipefail
root="$1"
release_id="$2"
incoming="$root/.incoming/$release_id"
release="$root/releases/$release_id"

cd "$incoming"
sha256sum --check --strict SHA256SUMS
mkdir -p bin docroot
mv demo_server bin/demo_server
mv xplayer_playlist docroot/resource
mv "$incoming" "$release"

temporary_link="$root/.current.$release_id"
ln -s "releases/$release_id" "$temporary_link"
mv -Tf "$temporary_link" "$root/current"
printf 'Published: %s\n' "$release"
ALIYUN_PUBLISH

remote_created=0
remote_incoming=""

cat <<EOF

Deployment completed.

Current server: $REMOTE_ROOT/current/bin/demo_server
Current list  : $REMOTE_ROOT/current/docroot/resource/playlist.json
Video MPDs    : $REMOTE_ROOT/current/docroot/resource/videos/*/manifest.mpd

Certificates were not copied. Once server.key and server.crt exist in
$REMOTE_ROOT/runtime, start on Aliyun with:

  cd $REMOTE_ROOT/runtime
  ../current/bin/demo_server \\
    -p 8443 -D ../current/docroot \\
    -l i -L ../logs/slog.log -c c \\
    -s minrtt -M -X -Y -R 2
EOF
