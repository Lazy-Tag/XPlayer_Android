#!/usr/bin/env bash

set -Eeuo pipefail

TENGINE_ROOT="${TENGINE_ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)}"
CURRENT="$TENGINE_ROOT/current"
QUIC_PID_FILE="$TENGINE_ROOT/run/tengine-quic.pid"
TCP_PID_FILE="$TENGINE_ROOT/run/tengine-tcp.pid"
LOCK_FILE="$TENGINE_ROOT/run/service.lock"
ACTION="${1:-status}"
MAX_LOG_KIB="${MAX_LOG_KIB:-393216}"
MIN_FREE_KIB="${MIN_FREE_KIB:-524288}"

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

[[ "$TENGINE_ROOT" == /* && "$TENGINE_ROOT" != "/" ]] \
    || die "unsafe TENGINE_ROOT: $TENGINE_ROOT"
case "/$TENGINE_ROOT/" in *"/../"*|*"/./"*) die "dot segment in TENGINE_ROOT" ;; esac

mkdir -p "$TENGINE_ROOT/run" "$TENGINE_ROOT/logs"
exec 9>"$LOCK_FILE"
flock -w 20 9 || die "could not acquire service lock"

binary="$CURRENT/sbin/tengine"
prefix="$CURRENT/"
quic_config="conf/tengine.conf"
tcp_config="conf/tengine-tcp.conf"

read_pid() {
    local pid_file="$1"
    [[ -s "$pid_file" ]] || return 1
    local pid
    read -r pid < "$pid_file"
    [[ "$pid" =~ ^[1-9][0-9]*$ ]] || return 1
    printf '%s\n' "$pid"
}

is_running() {
    local pid_file="$1" expected_config="$2" pid
    pid="$(read_pid "$pid_file")" || return 1
    kill -0 "$pid" 2>/dev/null || return 1
    local args
    args="$(ps -p "$pid" -o args= 2>/dev/null || true)"
    [[ "$args" == *"nginx: master process"* \
        && "$args" == *tengine* \
        && "$args" == *"-c $expected_config"* ]] || return 1
    return 0
}

configured_port() {
    local metadata="$CURRENT/BUILD-METADATA.txt"
    [[ -r "$metadata" ]] || return 1
    awk -F= '$1 == "canary_udp_port" { print $2; found=1; exit }
        END { if (!found) exit 1 }' "$metadata"
}

socket_ready() {
    local protocol="$1" port="$2" args
    case "$protocol" in
        udp) args=(-H -lun) ;;
        tcp) args=(-H -ltn) ;;
        *) return 1 ;;
    esac
    ss "${args[@]}" | awk -v suffix=":$port" '
        length($4) >= length(suffix) &&
        substr($4, length($4) - length(suffix) + 1) == suffix { found=1 }
        END { exit(found ? 0 : 1) }
    '
}

log_usage_kib() {
    du -sk "$TENGINE_ROOT/logs" 2>/dev/null | awk '{print $1 + 0}'
}

free_space_kib() {
    df -Pk "$TENGINE_ROOT" | awk 'NR == 2 {print $4 + 0}'
}

print_status() {
    local quic_pid tcp_pid port log_kib free_kib udp=down tcp=down
    quic_pid="$(read_pid "$QUIC_PID_FILE" 2>/dev/null || printf '-')"
    tcp_pid="$(read_pid "$TCP_PID_FILE" 2>/dev/null || printf '-')"
    port="$(configured_port)"
    log_kib="$(log_usage_kib)"
    free_kib="$(free_space_kib)"
    socket_ready udp "$port" && udp=up || udp=down
    socket_ready tcp "$port" && tcp=up || tcp=down
    printf 'running quic_pid=%s tcp_pid=%s current=%s udp_%s=%s tcp_%s=%s logs_kib=%s max_logs_kib=%s free_kib=%s\n' \
        "$quic_pid" "$tcp_pid" "$(readlink -f "$CURRENT")" \
        "$port" "$udp" "$port" "$tcp" \
        "$log_kib" "$MAX_LOG_KIB" "$free_kib"
}

health_check() {
    is_running "$QUIC_PID_FILE" "$quic_config" \
        || die "Tengine QUIC process is not running"
    is_running "$TCP_PID_FILE" "$tcp_config" \
        || die "Tengine TCP fallback process is not running"
    local port log_kib free_kib
    port="$(configured_port)" || die "release metadata has no canary port"
    socket_ready udp "$port" || die "UDP/$port listener is unavailable"
    socket_ready tcp "$port" || die "TCP/$port listener is unavailable"
    log_kib="$(log_usage_kib)"
    free_kib="$(free_space_kib)"
    (( log_kib <= MAX_LOG_KIB )) \
        || die "log budget exceeded: ${log_kib}KiB > ${MAX_LOG_KIB}KiB"
    (( free_kib >= MIN_FREE_KIB )) \
        || die "low disk space: ${free_kib}KiB < ${MIN_FREE_KIB}KiB"
    config_test
    print_status
}

config_test() {
    [[ -x "$binary" ]] || die "missing Tengine binary: $binary"
    # The service manager owns fd 9 for flock serialization.  Tengine
    # daemonizes, so never let the daemon or one-shot control processes
    # inherit that descriptor and keep service.lock held after this script
    # exits.
    "$binary" -p "$prefix" -c "$quic_config" -t 9>&-
    "$binary" -p "$prefix" -c "$tcp_config" -t 9>&-
}

start_instance() {
    local label="$1" pid_file="$2" instance_config="$3"
    if is_running "$pid_file" "$instance_config"; then
        printf 'Tengine %s is already running (pid=%s).\n' \
            "$label" "$(read_pid "$pid_file")"
        return 0
    fi
    if [[ -e "$pid_file" ]]; then
        mv "$pid_file" "$pid_file.stale.$(date -u '+%Y%m%dT%H%M%SZ')"
    fi
    "$binary" -p "$prefix" -c "$instance_config" 9>&-
    for _ in $(seq 1 50); do
        if is_running "$pid_file" "$instance_config"; then
            printf 'Tengine %s started (pid=%s).\n' \
                "$label" "$(read_pid "$pid_file")"
            return 0
        fi
        sleep 0.1
    done
    printf 'Tengine %s did not become healthy\n' "$label" >&2
    return 1
}

stop_instance() {
    local label="$1" pid_file="$2" instance_config="$3" graceful_ticks="$4"
    if ! is_running "$pid_file" "$instance_config"; then
        printf 'Tengine %s is not running.\n' "$label"
        return 0
    fi
    local pid
    pid="$(read_pid "$pid_file")"
    "$binary" -p "$prefix" -c "$instance_config" -s quit 9>&-
    for _ in $(seq 1 "$graceful_ticks"); do
        if ! kill -0 "$pid" 2>/dev/null; then
            rm -f "$pid_file"
            printf 'Tengine %s stopped.\n' "$label"
            return 0
        fi
        sleep 0.1
    done
    local args
    args="$(ps -p "$pid" -o args= 2>/dev/null || true)"
    [[ "$args" == *"nginx: master process"* \
        && "$args" == *"$CURRENT/sbin/tengine"* \
        && "$args" == *"-c $instance_config"* ]] \
        || die "refusing to terminate unexpected $label pid=$pid args=$args"
    kill -TERM "$pid"
    for _ in $(seq 1 100); do
        if ! kill -0 "$pid" 2>/dev/null; then
            rm -f "$pid_file"
            printf 'Tengine %s stopped after bounded shutdown fallback.\n' "$label"
            return 0
        fi
        sleep 0.1
    done
    die "Tengine $label did not stop after graceful and TERM windows (pid=$pid)"
}

start_service() {
    if is_running "$QUIC_PID_FILE" "$quic_config" \
        && is_running "$TCP_PID_FILE" "$tcp_config"; then
        printf 'Tengine QUIC/TCP processes are already running (quic_pid=%s tcp_pid=%s).\n' \
            "$(read_pid "$QUIC_PID_FILE")" "$(read_pid "$TCP_PID_FILE")"
        return 0
    fi

    # Repair a degraded half-start before creating either listener.
    stop_instance tcp "$TCP_PID_FILE" "$tcp_config" 100 || true
    stop_instance quic "$QUIC_PID_FILE" "$quic_config" 650 || true
    config_test
    start_instance quic "$QUIC_PID_FILE" "$quic_config" || \
        die "could not start UDP/QUIC process; inspect error-quic.log"
    if ! start_instance tcp "$TCP_PID_FILE" "$tcp_config"; then
        stop_instance quic "$QUIC_PID_FILE" "$quic_config" 650 || true
        die "could not start TCP fallback process; inspect error-tcp.log"
    fi
}

stop_service() {
    local result=0
    stop_instance tcp "$TCP_PID_FILE" "$tcp_config" 100 || result=1
    # XQUIC can retain a closing connection until its configured 60-second
    # idle timer expires. Preserve graceful shutdown for one full interval.
    stop_instance quic "$QUIC_PID_FILE" "$quic_config" 650 || result=1
    return "$result"
}

case "$ACTION" in
    start) start_service ;;
    stop) stop_service ;;
    restart) stop_service; start_service ;;
    test) config_test ;;
    health) health_check ;;
    status)
        if is_running "$QUIC_PID_FILE" "$quic_config" \
            && is_running "$TCP_PID_FILE" "$tcp_config"; then
            print_status
        else
            printf 'stopped-or-degraded current=%s quic_running=%s tcp_running=%s\n' \
                "$(readlink -f "$CURRENT" 2>/dev/null || true)" \
                "$(is_running "$QUIC_PID_FILE" "$quic_config" && printf yes || printf no)" \
                "$(is_running "$TCP_PID_FILE" "$tcp_config" && printf yes || printf no)"
            exit 1
        fi
        ;;
    *) die "usage: $0 {start|stop|restart|test|status|health}" ;;
esac
