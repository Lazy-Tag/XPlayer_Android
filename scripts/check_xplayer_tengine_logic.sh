#!/usr/bin/env bash

set -Eeuo pipefail

TARGET_HOST="${TARGET_HOST:-media.invalid}"
REMOTE_ROOT="${REMOTE_ROOT:-/srv/xplayer-tengine}"
AFTER=""
STRICT=0

usage() {
    cat <<'EOF'
Summarize low-volume, once-per-connection XPlayer algorithm evidence emitted
by the instrumented Tengine libxquic.so.

Usage:
  scripts/check_xplayer_tengine_logic.sh [--after 'YYYY/MM/DD HH:MM:SS'] [--strict]

--strict requires retained real-device evidence for all of:
  * an XPlayer multipath server connection;
  * deadline threshold evaluation and at least one reinjection decision;
  * Amphi scheduling with at least two positive and sendable streams.

The source log is bounded/rotated by Tengine. No packet-level log is enabled.
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --after)
            [[ $# -ge 2 ]] || { printf 'missing --after value\n' >&2; exit 2; }
            AFTER="$2"; shift 2 ;;
        --strict) STRICT=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) printf 'unknown argument: %s\n' "$1" >&2; exit 2 ;;
    esac
done

case "$TARGET_HOST" in
    ""|*[!A-Za-z0-9_.@-]*) printf 'unsafe TARGET_HOST: %s\n' "$TARGET_HOST" >&2; exit 2 ;;
esac
[[ "$REMOTE_ROOT" == /* && "$REMOTE_ROOT" != "/" ]] || {
    printf 'unsafe REMOTE_ROOT: %s\n' "$REMOTE_ROOT" >&2
    exit 2
}
if [[ -n "$AFTER" && ! "$AFTER" =~ ^[0-9]{4}/[0-9]{2}/[0-9]{2}[[:space:]][0-9]{2}:[0-9]{2}:[0-9]{2}$ ]]; then
    printf 'invalid --after timestamp: %s\n' "$AFTER" >&2
    exit 2
fi

tmp="$(mktemp "${TMPDIR:-/tmp}/xplayer-logic.XXXXXX")"
trap 'rm -f "$tmp"' EXIT

ssh -o ConnectTimeout=15 "$TARGET_HOST" bash -s -- "$REMOTE_ROOT" <<'REMOTE' >"$tmp"
set -Eeuo pipefail
root="$1"
[[ -d "$root/logs" ]] || exit 0
find "$root/logs" -maxdepth 1 -type f -name 'xquic.log*' -exec \
    grep -hF '|xplayer_logic|' {} + 2>/dev/null || true
REMOTE

python3 - "$tmp" "$AFTER" "$STRICT" <<'PY'
import re
import sys
from pathlib import Path

path, after, strict_text = sys.argv[1:]
strict = strict_text == "1"
number_fields = (
    "mp_enable",
    "mp_scheduler_t",
    "qoe_stream_size",
    "deadline_threshold_checks",
    "deadline_reinject_decisions",
    "deadline_high_buffer_skips",
    "amphi_multistream_rounds",
    "amphi_positive_streams_max",
    "amphi_sendable_streams_max",
)

records = []
for raw in Path(path).read_text(encoding="utf-8", errors="replace").splitlines():
    if after and raw[:19] < after:
        continue
    if "|xplayer_logic|" not in raw:
        continue
    record = {"raw": raw, "role": "unknown"}
    role = re.search(r"\|role:([^|]+)", raw)
    if role:
        record["role"] = role.group(1)
    for field in number_fields:
        match = re.search(rf"\|{re.escape(field)}:([0-9]+)", raw)
        record[field] = int(match.group(1)) if match else 0
    if record["role"] == "server":
        records.append(record)

totals = {field: sum(record[field] for record in records) for field in number_fields}
positive_max = max((r["amphi_positive_streams_max"] for r in records), default=0)
sendable_max = max((r["amphi_sendable_streams_max"] for r in records), default=0)
mp_connections = sum(1 for r in records if r["mp_enable"] == 1)
amphi_connections = sum(1 for r in records if r["amphi_multistream_rounds"] > 0)

print(f"server_connections={len(records)} multipath_connections={mp_connections}")
print(
    "deadline_threshold_checks="
    f"{totals['deadline_threshold_checks']} "
    f"reinjection_decisions={totals['deadline_reinject_decisions']} "
    f"high_buffer_skips={totals['deadline_high_buffer_skips']}"
)
print(
    f"amphi_connections={amphi_connections} "
    f"multistream_rounds={totals['amphi_multistream_rounds']} "
    f"positive_streams_max={positive_max} sendable_streams_max={sendable_max}"
)

failures = []
if not records:
    failures.append("no instrumented XPlayer server connection was found")
if mp_connections == 0:
    failures.append("no server connection negotiated XPlayer multipath")
if totals["deadline_threshold_checks"] == 0:
    failures.append("deadline threshold logic was never evaluated")
if totals["deadline_reinject_decisions"] == 0:
    failures.append("no threshold-based deadline reinjection decision was observed")
if not (totals["amphi_multistream_rounds"] > 0 and positive_max >= 2 and sendable_max >= 2):
    failures.append("Amphi never scheduled two simultaneously positive/sendable streams")

if strict and failures:
    for failure in failures:
        print(f"MISSING: {failure}", file=sys.stderr)
    raise SystemExit(1)
if failures:
    for failure in failures:
        print(f"pending: {failure}")
PY
