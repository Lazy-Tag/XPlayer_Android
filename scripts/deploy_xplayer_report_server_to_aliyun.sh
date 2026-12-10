#!/usr/bin/env bash

set -Eeuo pipefail

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
TARGET_HOST="${TARGET_HOST:-media.invalid}"
REMOTE_ROOT="${REMOTE_ROOT:-/srv/xplayer-media/report}"
REPORT_PORT="${REPORT_PORT:-8444}"
REPORT_TIMEZONE="${REPORT_TIMEZONE:-Asia/Shanghai}"
DRY_RUN=0

usage() {
    cat <<'EOF'
Deploy the dependency-free XPlayer QoE/rating receiver to Aliyun, start it in
the background, and install a user crontab @reboot entry.

Usage:
  scripts/deploy_xplayer_report_server_to_aliyun.sh [--dry-run]

Environment overrides:
  TARGET_HOST  SSH alias (default: media.invalid)
  REMOTE_ROOT  Target directory
  REPORT_PORT  TCP listen port (default: 8444)
  REPORT_TIMEZONE  IANA timezone for daily files (default: Asia/Shanghai)

Reports are persisted at
<REMOTE_ROOT>/data/YYYY-MM-DD/qoe-ratings.jsonl. Deployment does not delete
earlier releases or reports and does not require sudo.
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

case "$TARGET_HOST" in
    ""|*[!A-Za-z0-9_.@-]*) die "unsafe SSH alias: $TARGET_HOST" ;;
esac
[[ "$REMOTE_ROOT" == /* && "$REMOTE_ROOT" != "/" ]] \
    || die "REMOTE_ROOT must be an absolute path other than /"
case "/$REMOTE_ROOT/" in
    *"/../"*|*"/./"*) die "REMOTE_ROOT contains . or .." ;;
esac
case "$REMOTE_ROOT" in
    *[!A-Za-z0-9_./-]*) die "REMOTE_ROOT contains unsupported characters" ;;
esac
[[ "$REPORT_PORT" =~ ^[0-9]+$ ]] \
    && (( REPORT_PORT >= 1 && REPORT_PORT <= 65535 )) \
    || die "REPORT_PORT must be in 1..65535"
case "$REPORT_TIMEZONE" in
    ""|*[!A-Za-z0-9_+./-]*|*".."*) die "unsafe REPORT_TIMEZONE: $REPORT_TIMEZONE" ;;
esac

server="$SCRIPT_DIR/xplayer_report_server.py"
manager="$SCRIPT_DIR/xplayer_report_service.sh"
[[ -s "$server" && -s "$manager" ]] || die "receiver sources are missing"
for tool in ssh scp shasum date; do
    command -v "$tool" >/dev/null 2>&1 || die "missing local command: $tool"
done

payload_hash="$({ shasum -a 256 "$server"; shasum -a 256 "$manager"; } \
    | shasum -a 256 | awk '{print $1}')"
release_id="$(date -u '+%Y%m%dT%H%M%SZ')-${payload_hash:0:12}"
incoming="$REMOTE_ROOT/.incoming/$release_id"
release="$REMOTE_ROOT/releases/$release_id"

printf 'Target  : %s:%s\n' "$TARGET_HOST" "$REMOTE_ROOT"
printf 'Release : %s\n' "$release_id"
printf 'Port    : TCP/%s\n' "$REPORT_PORT"
printf 'Timezone: %s\n' "$REPORT_TIMEZONE"

ssh -o ConnectTimeout=15 "$TARGET_HOST" \
    bash -s -- "$REMOTE_ROOT" "$REPORT_PORT" "$REPORT_TIMEZONE" "$DRY_RUN" <<'CHECK'
set -Eeuo pipefail
root="$1"
port="$2"
timezone="$3"
dry_run="$4"
command -v python3 >/dev/null || { printf 'python3 is required\n' >&2; exit 1; }
command -v crontab >/dev/null || { printf 'crontab is required\n' >&2; exit 1; }
command -v flock >/dev/null || { printf 'flock is required\n' >&2; exit 1; }
if [[ -e "$root" ]]; then
    [[ -d "$root" && -w "$root" ]] || { printf 'not writable: %s\n' "$root" >&2; exit 1; }
else
    parent="$(dirname "$root")"
    [[ -d "$parent" && -w "$parent" ]] || { printf 'cannot create under: %s\n' "$parent" >&2; exit 1; }
fi
python3 - "$port" "$timezone" <<'PY'
import socket
import sys
from zoneinfo import ZoneInfo, ZoneInfoNotFoundError

port = int(sys.argv[1])
try:
    ZoneInfo(sys.argv[2])
except ZoneInfoNotFoundError as error:
    raise SystemExit(f"unknown report timezone: {sys.argv[2]}") from error
with socket.socket() as sock:
    sock.settimeout(0.2)
    # A healthy existing receiver is allowed; deployment will restart it.
    try:
        sock.connect(("127.0.0.1", port))
    except OSError:
        pass
PY
[[ "$dry_run" == "0" ]] || printf 'Dry-run: target will not be modified.\n'
CHECK

if [[ $DRY_RUN -eq 1 ]]; then
    printf 'Dry-run passed. No remote files were changed.\n'
    exit 0
fi

ssh -o ConnectTimeout=15 "$TARGET_HOST" \
    bash -s -- "$REMOTE_ROOT" "$release_id" <<'PREPARE'
set -Eeuo pipefail
root="$1"
release_id="$2"
incoming="$root/.incoming/$release_id"
release="$root/releases/$release_id"
mkdir -p "$root/.incoming" "$root/releases" "$root/data" "$root/logs" "$root/run"
chmod 0700 "$root/data" "$root/run"
[[ ! -e "$incoming" && ! -e "$release" ]] || { printf 'release exists\n' >&2; exit 1; }
mkdir "$incoming"
PREPARE

scp -p -o ConnectTimeout=15 "$server" "$manager" "$TARGET_HOST:$incoming/"

ssh -o ConnectTimeout=15 "$TARGET_HOST" \
    bash -s -- "$REMOTE_ROOT" "$release_id" "$REPORT_PORT" "$REPORT_TIMEZONE" <<'PUBLISH'
set -Eeuo pipefail
root="$1"
release_id="$2"
port="$3"
timezone="$4"
incoming="$root/.incoming/$release_id"
release="$root/releases/$release_id"

chmod 0755 "$incoming/xplayer_report_server.py" "$incoming/xplayer_report_service.sh"
python3 -m py_compile "$incoming/xplayer_report_server.py"
python3 "$incoming/xplayer_report_server.py" \
    --output "$root/data/qoe-ratings.jsonl" --timezone "$timezone" --check
mv "$incoming" "$release"
temporary_link="$root/.current.$release_id"
ln -s "releases/$release_id" "$temporary_link"
mv -Tf "$temporary_link" "$root/current"
cp -p "$release/xplayer_report_service.sh" "$root/xplayer_report_service.sh"

cron_tmp="$(mktemp)"
trap 'rm -f "$cron_tmp"' EXIT
crontab -l 2>/dev/null \
    | grep -v 'xplayer-report-service-managed' >"$cron_tmp" || true
printf '@reboot REPORT_ROOT=%s REPORT_PORT=%s REPORT_TIMEZONE=%s %s start # xplayer-report-service-managed\n' \
    "$root" "$port" "$timezone" "$root/xplayer_report_service.sh" >>"$cron_tmp"
printf '* * * * * REPORT_ROOT=%s REPORT_PORT=%s REPORT_TIMEZONE=%s %s start >/dev/null 2>&1 # xplayer-report-service-managed\n' \
    "$root" "$port" "$timezone" "$root/xplayer_report_service.sh" >>"$cron_tmp"
crontab "$cron_tmp"

REPORT_ROOT="$root" REPORT_PORT="$port" REPORT_TIMEZONE="$timezone" \
    "$root/xplayer_report_service.sh" restart
REPORT_ROOT="$root" REPORT_PORT="$port" REPORT_TIMEZONE="$timezone" \
    "$root/xplayer_report_service.sh" status
PUBLISH

printf '\nDeployment completed. Health check:\n'
printf '  curl http://%s:%s/healthz\n' "$TARGET_HOST" "$REPORT_PORT"
printf 'Playlist metadata:\n'
printf '  curl http://%s:%s/playlist\n' "$TARGET_HOST" "$REPORT_PORT"
printf 'Daily JSONL pattern:\n  %s:%s/data/YYYY-MM-DD/qoe-ratings.jsonl\n' \
    "$TARGET_HOST" "$REMOTE_ROOT"
printf '\nAliyun security group/firewall must allow inbound TCP/%s.\n' "$REPORT_PORT"
