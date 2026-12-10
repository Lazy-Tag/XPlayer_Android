#!/usr/bin/env bash

set -Eeuo pipefail

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
REPORT_ROOT="${REPORT_ROOT:-$SCRIPT_DIR}"
REPORT_BIND="${REPORT_BIND:-0.0.0.0}"
REPORT_PORT="${REPORT_PORT:-8444}"
REPORT_TIMEZONE="${REPORT_TIMEZONE:-Asia/Shanghai}"
PYTHON_BIN="${PYTHON_BIN:-/usr/bin/python3}"
CURRENT_SERVER="$REPORT_ROOT/current/xplayer_report_server.py"
RUN_DIR="$REPORT_ROOT/run"
LOG_DIR="$REPORT_ROOT/logs"
DATA_DIR="$REPORT_ROOT/data"
PID_FILE="$RUN_DIR/xplayer-report.pid"
LOCK_FILE="$RUN_DIR/xplayer-report.lock"
LOG_FILE="$LOG_DIR/xplayer-report.log"
OUTPUT_TEMPLATE="$DATA_DIR/qoe-ratings.jsonl"
OUTPUT_PATTERN="$DATA_DIR/YYYY-MM-DD/qoe-ratings.jsonl"
# REPORT_ROOT defaults to <media-root>/report, so the sibling media deployment
# can atomically replace current while this process reloads playlist.json.
PLAYLIST_FILE="${PLAYLIST_FILE:-$(dirname "$REPORT_ROOT")/current/docroot/resource/playlist.json}"

is_running() {
    [[ -s "$PID_FILE" ]] || return 1
    local pid
    pid="$(cat "$PID_FILE")"
    [[ "$pid" =~ ^[0-9]+$ ]] || return 1
    kill -0 "$pid" 2>/dev/null || return 1
    # A stale PID file must never make stop/restart signal an unrelated
    # process after PID reuse.
    [[ -r "/proc/$pid/cmdline" ]] || return 1
    grep -Fqa -- "$CURRENT_SERVER" "/proc/$pid/cmdline"
}

start_service() {
    [[ -x "$PYTHON_BIN" ]] || { printf 'python is unavailable: %s\n' "$PYTHON_BIN" >&2; exit 1; }
    [[ -f "$CURRENT_SERVER" ]] || { printf 'receiver is unavailable: %s\n' "$CURRENT_SERVER" >&2; exit 1; }
    mkdir -p "$RUN_DIR" "$LOG_DIR" "$DATA_DIR"
    chmod 0700 "$RUN_DIR" "$DATA_DIR"
    if is_running; then
        printf 'XPlayer report receiver already running (pid=%s)\n' "$(cat "$PID_FILE")"
        return
    fi
    rm -f "$PID_FILE"
    nohup "$PYTHON_BIN" "$CURRENT_SERVER" \
        --bind "$REPORT_BIND" \
        --port "$REPORT_PORT" \
        --output "$OUTPUT_TEMPLATE" \
        --timezone "$REPORT_TIMEZONE" \
        --playlist "$PLAYLIST_FILE" \
        >>"$LOG_FILE" 2>&1 </dev/null 9>&- &
    local pid=$!
    printf '%s\n' "$pid" >"$PID_FILE"
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        if ! kill -0 "$pid" 2>/dev/null; then
            printf 'XPlayer report receiver exited during startup; see %s\n' "$LOG_FILE" >&2
            rm -f "$PID_FILE"
            exit 1
        fi
        if "$PYTHON_BIN" - "$REPORT_PORT" <<'PY' >/dev/null 2>&1
import sys
import urllib.request

with urllib.request.urlopen(f"http://127.0.0.1:{int(sys.argv[1])}/healthz", timeout=1) as response:
    if response.status != 200:
        raise SystemExit(1)
PY
        then
            printf 'XPlayer report receiver started (pid=%s, port=%s, playlist=%s)\n' \
                "$pid" "$REPORT_PORT" "$PLAYLIST_FILE"
            return
        fi
        sleep 0.2
    done
    printf 'XPlayer report receiver did not become healthy; see %s\n' "$LOG_FILE" >&2
    kill "$pid" 2>/dev/null || true
    rm -f "$PID_FILE"
    exit 1
}

stop_service() {
    if ! is_running; then
        rm -f "$PID_FILE"
        printf 'XPlayer report receiver is not running\n'
        return
    fi
    local pid
    pid="$(cat "$PID_FILE")"
    kill -TERM "$pid"
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        kill -0 "$pid" 2>/dev/null || break
        sleep 0.2
    done
    if kill -0 "$pid" 2>/dev/null; then
        printf 'receiver did not stop after SIGTERM (pid=%s)\n' "$pid" >&2
        exit 1
    fi
    rm -f "$PID_FILE"
    printf 'XPlayer report receiver stopped\n'
}

status_service() {
    if is_running; then
        printf 'running pid=%s port=%s output=%s timezone=%s playlist=%s\n' \
            "$(cat "$PID_FILE")" "$REPORT_PORT" "$OUTPUT_PATTERN" \
            "$REPORT_TIMEZONE" "$PLAYLIST_FILE"
    else
        printf 'stopped\n'
        return 1
    fi
}

mkdir -p "$RUN_DIR"
command -v flock >/dev/null 2>&1 || {
    printf 'flock is required to serialize service lifecycle operations\n' >&2
    exit 1
}
exec 9>"$LOCK_FILE"
flock -w 10 9 || {
    printf 'timed out waiting for XPlayer report service lifecycle lock\n' >&2
    exit 1
}

case "${1:-}" in
    start) start_service ;;
    stop) stop_service ;;
    restart)
        stop_service
        start_service
        ;;
    status) status_service ;;
    *)
        printf 'Usage: %s {start|stop|restart|status}\n' "$0" >&2
        exit 2
        ;;
esac
