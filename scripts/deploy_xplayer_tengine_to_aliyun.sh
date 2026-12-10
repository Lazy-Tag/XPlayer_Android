#!/usr/bin/env bash

set -Eeuo pipefail

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
REPO_ROOT="$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)"
TARGET_HOST="${TARGET_HOST:-media.invalid}"
REMOTE_ROOT="${REMOTE_ROOT:-/srv/xplayer-tengine}"
MEDIA_ROOT="${MEDIA_ROOT:-/srv/xplayer-media/current/docroot}"
MEDIA_4K_ROOT="${MEDIA_4K_ROOT:-/srv/xplayer-4k-media/current}"
CERTIFICATE="${CERTIFICATE:-$REMOTE_ROOT/tls/server.crt}"
PRIVATE_KEY="${PRIVATE_KEY:-$REMOTE_ROOT/tls/server.key}"
APP_CA_CERT="${APP_CA_CERT:-}"
EXPECTED_SERVER_IP="${EXPECTED_SERVER_IP:-}"
CANARY_PORT="${CANARY_PORT:-443}"
SCHEDULER="${SCHEDULER:-minrtt}"
JOBS="${JOBS:-2}"
ALLOW_CUTOVER="${ALLOW_CUTOVER:-0}"
REUSE_PINNED_TENGINE="${REUSE_PINNED_TENGINE:-0}"
DRY_RUN=0

XQUIC_COMMIT="aca19f9f56bf1340746236593da8828c767516a4"
TENGINE_COMMIT="fefc1e39c512c5fae3abff88e9c6041e4669e08f"
TENGINE_URL="https://github.com/alibaba/tengine/archive/$TENGINE_COMMIT.tar.gz"
TENGINE_SHA256="8fc008403fb4e6e036164b4b7565321eae21763c48da830765c350e73b6f659c"
TONGSUO_URL="https://github.com/Tongsuo-Project/Tongsuo/archive/refs/tags/8.4.0.tar.gz"
TONGSUO_SHA256="57c2741750a699bfbdaa1bbe44a5733e9c8fc65d086c210151cfbc2bbd6fc975"
XQUIC_SO="${XQUIC_SO:-$REPO_ROOT/build/tengine-xquic/libxquic.so}"
CACHE_DIR="${CACHE_DIR:-$REPO_ROOT/build/tengine-source-cache}"
REFERENCE_DIR="${REFERENCE_DIR:-$REPO_ROOT/reference}"

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

usage() {
    cat <<'EOF'
Build the pinned official Tengine/Tongsuo sources on Aliyun, link them to the
single libxquic.so compiled by Devbox, and deploy isolated UDP/QUIC and
TCP/HTTPS fallback processes on the standard numeric port 443.

Usage:
  scripts/deploy_xplayer_tengine_to_aliyun.sh [--dry-run]

Data boundary:
  * Devbox contributes ONLY build/tengine-xquic/libxquic.so.
  * Official Tengine/Tongsuo archives are downloaded and checksum-verified by
    this local coordinator, then built on Aliyun.
  * The small XQUIC public-header SDK is generated from the local exact target
    commit/configuration. No Devbox source tree is uploaded to Aliyun.

Environment overrides:
  TARGET_HOST   Aliyun SSH alias
  REMOTE_ROOT   canary runtime root
  MEDIA_ROOT    existing read-only media document root
  MEDIA_4K_ROOT independently published 4K media root
  CERTIFICATE   existing server certificate
  PRIVATE_KEY   existing server private key
  APP_CA_CERT   certificate pinned by the Android TCP fallback
  EXPECTED_SERVER_IP required certificate IP SAN
  CANARY_PORT   UDP QUIC and TCP fallback port (default: standard port 443)
  SCHEDULER     minrtt (default) or chorus
  XQUIC_SO      local Devbox compiler output
  JOBS          Aliyun compile parallelism (default: 2)
  REUSE_PINNED_TENGINE=1 reuses the current immutable pinned Tengine binary
                and only publishes the newly verified SO/config/runtime files

The existing demo_server on UDP/8443 is never stopped. Port 8443 is rejected
unless ALLOW_CUTOVER=1 is explicitly supplied in a later, separate cutover.
EOF
}

case "${1:-}" in
    "") ;;
    --dry-run) DRY_RUN=1 ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown argument: $1" ;;
esac
[[ $# -le 1 ]] || die "too many arguments"

: "${APP_CA_CERT:?Set APP_CA_CERT to the local deployment certificate path}"
: "${EXPECTED_SERVER_IP:?Set EXPECTED_SERVER_IP to the certificate IP SAN}"
case "$TARGET_HOST" in
    ""|*[!A-Za-z0-9_.@-]*) die "unsafe TARGET_HOST: $TARGET_HOST" ;;
esac
for path in "$REMOTE_ROOT" "$MEDIA_ROOT" "$MEDIA_4K_ROOT" "$CERTIFICATE" "$PRIVATE_KEY" \
    "$APP_CA_CERT" "$XQUIC_SO" "$CACHE_DIR" "$REFERENCE_DIR"; do
    [[ "$path" == /* && "$path" != "/" ]] || die "unsafe absolute path: $path"
    case "/$path/" in *"/../"*|*"/./"*) die "dot segment in path: $path" ;; esac
done
[[ "$CANARY_PORT" =~ ^[0-9]+$ ]] && (( CANARY_PORT >= 1 && CANARY_PORT <= 65535 )) \
    || die "CANARY_PORT must be in 1..65535"
if [[ "$CANARY_PORT" == "8443" && "$ALLOW_CUTOVER" != "1" ]]; then
    die "UDP/8443 is the protected demo_server port; use standard UDP/443"
fi
case "$SCHEDULER" in minrtt|chorus) ;; *) die "SCHEDULER must be minrtt or chorus" ;; esac
[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || die "JOBS must be positive"

for tool in curl git openssl patch scp ssh shasum tar mktemp file; do
    command -v "$tool" >/dev/null 2>&1 || die "missing local command: $tool"
done
[[ -s "$XQUIC_SO" ]] || die "missing Devbox compiler output: $XQUIC_SO"
[[ -s "$APP_CA_CERT" ]] || die "missing Android fallback CA certificate: $APP_CA_CERT"
[[ -d "$REFERENCE_DIR/.git" ]] || die "REFERENCE_DIR is not a git checkout"
[[ "$(git -C "$REFERENCE_DIR" rev-parse "$XQUIC_COMMIT^{commit}")" == "$XQUIC_COMMIT" ]] \
    || die "local reference does not contain exact xquic target"

tengine_patch="$SCRIPT_DIR/tengine/patches/tengine-xplayer.patch"
public_patch="$SCRIPT_DIR/tengine/patches/xquic-xplayer-public-api.patch"
quic_config_template="$SCRIPT_DIR/tengine/tengine-canary.conf.in"
tcp_config_template="$SCRIPT_DIR/tengine/tengine-tcp-fallback.conf.in"
service_script="$SCRIPT_DIR/tengine/xplayer_tengine_service.sh"
for file in "$tengine_patch" "$public_patch" "$quic_config_template" \
    "$tcp_config_template" "$service_script"; do
    [[ -s "$file" ]] || die "missing deployment input: $file"
done

mkdir -p "$CACHE_DIR"
download_verified() {
    local url="$1" output="$2" expected="$3"
    if [[ -s "$output" ]] \
        && [[ "$(shasum -a 256 "$output" | awk '{print $1}')" == "$expected" ]]; then
        return 0
    fi
    local temporary="$output.partial.$$"
    curl -fL --retry 4 --retry-delay 2 "$url" -o "$temporary"
    local actual
    actual="$(shasum -a 256 "$temporary" | awk '{print $1}')"
    [[ "$actual" == "$expected" ]] || die "source checksum mismatch for $url: $actual"
    mv "$temporary" "$output"
}

tengine_archive="$CACHE_DIR/tengine-$TENGINE_COMMIT.tar.gz"
tongsuo_archive="$CACHE_DIR/tongsuo-8.4.0.tar.gz"
download_verified "$TENGINE_URL" "$tengine_archive" "$TENGINE_SHA256"
download_verified "$TONGSUO_URL" "$tongsuo_archive" "$TONGSUO_SHA256"

temp_dir="$(mktemp -d "${TMPDIR:-/tmp}/xplayer-tengine-deploy.XXXXXX")"
trap 'rm -rf "$temp_dir"' EXIT
sdk_root="$temp_dir/xquic-sdk"
mkdir -p "$sdk_root/include/xquic"

# Public compile-time SDK only. These four headers are byte-identical to the
# target reference; xqc_configure.h records BBR2/RENO/COPA enabled and MP
# interop disabled, exactly matching the Devbox SO build.
for header in xqc_errno.h xqc_http3.h xquic.h xquic_typedef.h xqc_configure.h; do
    cp "$REPO_ROOT/xquic/src/main/cpp/share_libs/include/xquic/$header" \
       "$sdk_root/include/xquic/$header"
done
for header in xqc_errno.h xqc_http3.h xquic.h xquic_typedef.h; do
    cmp "$sdk_root/include/xquic/$header" "$REFERENCE_DIR/include/xquic/$header" >/dev/null \
        || die "local public header is not exact target: $header"
done
patch -d "$sdk_root" -p1 < "$public_patch" >/dev/null
tar -czf "$temp_dir/xquic-public-sdk.tar.gz" -C "$sdk_root" include

cp "$XQUIC_SO" "$temp_dir/libxquic.so"
cp "$tengine_patch" "$temp_dir/tengine-xplayer.patch"
cp "$quic_config_template" "$temp_dir/tengine-canary.conf.in"
cp "$tcp_config_template" "$temp_dir/tengine-tcp-fallback.conf.in"
cp "$service_script" "$temp_dir/xplayer_tengine_service.sh"
cp "$tengine_archive" "$temp_dir/tengine-source.tar.gz"
cp "$tongsuo_archive" "$temp_dir/tongsuo-source.tar.gz"

xquic_sha="$(shasum -a 256 "$temp_dir/libxquic.so" | awk '{print $1}')"
app_ca_der_sha="$(openssl x509 -in "$APP_CA_CERT" -outform DER \
    | shasum -a 256 | awk '{print $1}')"
payload_hash="$({
    shasum -a 256 "$temp_dir"/libxquic.so \
        "$temp_dir"/tengine-source.tar.gz \
        "$temp_dir"/tongsuo-source.tar.gz \
        "$temp_dir"/xquic-public-sdk.tar.gz \
        "$temp_dir"/tengine-xplayer.patch \
        "$temp_dir"/tengine-canary.conf.in \
        "$temp_dir"/tengine-tcp-fallback.conf.in \
        "$temp_dir"/xplayer_tengine_service.sh
    printf '%s\n' "$CANARY_PORT" "$SCHEDULER" "$MEDIA_ROOT" "$MEDIA_4K_ROOT"
} | shasum -a 256 | awk '{print $1}')"
release_id="tengine-${TENGINE_COMMIT:0:12}-xquic-${XQUIC_COMMIT:0:12}-$(date -u '+%Y%m%dT%H%M%SZ')-${payload_hash:0:12}"
remote_build="$REMOTE_ROOT/.build/$release_id"
remote_release="$REMOTE_ROOT/releases/$release_id"

printf 'Aliyun target : %s\n' "$TARGET_HOST"
printf 'Release       : %s\n' "$release_id"
printf 'Media origin  : UDP/QUIC %s, TCP fallback %s (isolated processes)\n' \
    "$CANARY_PORT" "$CANARY_PORT"
printf '4K media root : %s\n' "$MEDIA_4K_ROOT"
printf 'Scheduler     : %s\n' "$SCHEDULER"
printf 'libxquic.so   : %s (sha256=%s)\n' "$XQUIC_SO" "$xquic_sha"
printf 'TLS pin       : %s (DER sha256=%s)\n' "$APP_CA_CERT" "$app_ca_der_sha"
printf 'Source policy : official Tengine/Tongsuo + local public SDK; no Devbox source\n'

if [[ "$REUSE_PINNED_TENGINE" == "1" ]]; then
    printf 'Runtime mode  : reuse current pinned Aliyun-built Tengine binary\n'
fi

ssh -o ConnectTimeout=15 "$TARGET_HOST" bash -s -- \
    "$REMOTE_ROOT" "$MEDIA_ROOT" "$MEDIA_4K_ROOT" "$CERTIFICATE" "$PRIVATE_KEY" \
    "$CANARY_PORT" "$DRY_RUN" "$app_ca_der_sha" "$EXPECTED_SERVER_IP" \
    "$REUSE_PINNED_TENGINE" "$TENGINE_COMMIT" <<'PREFLIGHT'
set -Eeuo pipefail
root="$1"; media="$2"; media_4k="$3"; cert="$4"; key="$5"; port="$6"; dry="$7"
expected_cert_sha="$8"; expected_ip="$9"; shift 9
reuse_pinned="$1"; tengine_commit="$2"
for tool in gcc g++ make perl patch tar sha256sum openssl file readelf nm ldd flock crontab ss getcap setcap curl; do
    command -v "$tool" >/dev/null 2>&1 || {
        printf 'missing Aliyun build/runtime command: %s\n' "$tool" >&2
        exit 1
    }
done
if (( port < 1024 )); then
    if sudo -n true >/dev/null 2>&1; then
        printf 'Low-port capability preflight passed via non-interactive sudo.\n'
    elif [[ "$reuse_pinned" == "1" ]] \
        && [[ -f "$root/current/BUILD-METADATA.txt" ]] \
        && grep -Fx "tengine_commit=$tengine_commit" "$root/current/BUILD-METADATA.txt" >/dev/null \
        && getcap "$root/current/sbin/tengine" | grep -F 'cap_net_bind_service=ep' >/dev/null; then
        printf 'Low-port preflight passed by reusing the pinned capability-bearing Tengine binary.\n'
    elif [[ "$dry" == "1" ]]; then
        printf 'WARNING: UDP/%s requires CAP_NET_BIND_SERVICE; deployment needs non-interactive sudo for setcap.\n' "$port" >&2
    else
        printf 'UDP/%s requires CAP_NET_BIND_SERVICE, but non-interactive sudo is unavailable.\n' "$port" >&2
        printf 'Grant the deploy user narrowly scoped setcap permission, then retry.\n' >&2
        exit 1
    fi
fi
[[ -d "$media" && -r "$media/resource/playlist.json" ]] \
    || { printf 'media root/playlist is missing: %s\n' "$media" >&2; exit 1; }
[[ -d "$media_4k" && -r "$media_4k/playlist.json" ]] \
    || { printf '4K media root/playlist is missing: %s\n' "$media_4k" >&2; exit 1; }
[[ -r "$cert" && -r "$key" ]] \
    || { printf 'certificate or key is unreadable\n' >&2; exit 1; }
actual_cert_sha="$(openssl x509 -in "$cert" -outform DER | sha256sum | awk '{print $1}')"
[[ "$actual_cert_sha" == "$expected_cert_sha" ]] || {
    printf 'server certificate does not match the CA pinned in the APK\n' >&2
    printf 'expected=%s actual=%s\n' "$expected_cert_sha" "$actual_cert_sha" >&2
    exit 1
}
openssl x509 -in "$cert" -checkend 86400 -noout >/dev/null || {
    printf 'server certificate expires within 24 hours\n' >&2
    exit 1
}
openssl x509 -in "$cert" -noout -ext subjectAltName \
    | grep -F "IP Address:$expected_ip" >/dev/null || {
        printf 'server certificate lacks IP SAN for %s\n' "$expected_ip" >&2
        exit 1
    }
cert_pub="$(openssl x509 -in "$cert" -pubkey -noout | sha256sum | awk '{print $1}')"
key_pub="$(openssl pkey -in "$key" -pubout | sha256sum | awk '{print $1}')"
[[ "$cert_pub" == "$key_pub" ]] || {
    printf 'server certificate and private key do not match\n' >&2
    exit 1
}
if ss -lun | grep -E ":${port}([^0-9]|$)" >/dev/null; then
    if [[ ! -x "$root/xplayer_tengine_service.sh" ]]; then
        printf 'UDP/%s is already occupied by a non-managed listener\n' "$port" >&2
        exit 1
    fi
fi
if [[ -e "$root" ]]; then
    [[ -d "$root" && -w "$root" ]] || { printf 'not writable: %s\n' "$root" >&2; exit 1; }
else
    parent="$(dirname "$root")"
    [[ -d "$parent" && -w "$parent" ]] || { printf 'cannot create under %s\n' "$parent" >&2; exit 1; }
fi
printf 'Aliyun preflight passed (dry_run=%s).\n' "$dry"
PREFLIGHT

if [[ $DRY_RUN -eq 1 ]]; then
    printf 'Dry-run passed. No Aliyun files or processes were changed.\n'
    exit 0
fi

if [[ "$REUSE_PINNED_TENGINE" == "1" ]]; then
    runtime_input="$REMOTE_ROOT/.build/$release_id/input"
    ssh -o ConnectTimeout=15 "$TARGET_HOST" mkdir -p "$runtime_input"
    scp -p -o ConnectTimeout=15 \
        "$temp_dir/libxquic.so" \
        "$temp_dir/tengine-canary.conf.in" \
        "$temp_dir/tengine-tcp-fallback.conf.in" \
        "$temp_dir/xplayer_tengine_service.sh" \
        "$TARGET_HOST:$runtime_input/"
    ssh -o ServerAliveInterval=30 -o ServerAliveCountMax=20 "$TARGET_HOST" \
        bash -s -- "$REMOTE_ROOT" "$release_id" "$MEDIA_ROOT" "$MEDIA_4K_ROOT" \
        "$CERTIFICATE" "$PRIVATE_KEY" "$CANARY_PORT" "$SCHEDULER" "$xquic_sha" \
        "$TENGINE_COMMIT" "$XQUIC_COMMIT" "$app_ca_der_sha" <<'RUNTIME_PUBLISH'
set -Eeuo pipefail
root="$1"; release_id="$2"; media="$3"; media_4k="$4"; cert="$5"; key="$6"
port="$7"; scheduler="$8"; xquic_sha="$9"; shift 9
tengine_commit="$1"; xquic_commit="$2"; app_ca_der_sha="$3"
current="$(readlink -f "$root/current")"
stage="$root/.build/$release_id/stage"
input="$root/.build/$release_id/input"
release="$root/releases/$release_id"
case "$current" in "$root/releases/"*) ;; *) printf 'unsafe current target: %s\n' "$current" >&2; exit 1 ;; esac
[[ -f "$current/BUILD-METADATA.txt" ]] || { printf 'current release lacks provenance\n' >&2; exit 1; }
grep -Fx "tengine_commit=$tengine_commit" "$current/BUILD-METADATA.txt" >/dev/null
grep -Fx 'build_host=Aliyun' "$current/BUILD-METADATA.txt" >/dev/null
getcap "$current/sbin/tengine" | grep -F 'cap_net_bind_service=ep' >/dev/null
[[ ! -e "$stage" && ! -e "$release" ]] || { printf 'runtime release exists\n' >&2; exit 1; }
mkdir -p "$stage/lib" "$stage/conf" "$stage/bin" "$stage/logs" "$stage/run"
cp -al "$current/sbin" "$stage/sbin"
if [[ -d "$current/modules" ]]; then
    cp -al "$current/modules" "$stage/modules"
fi
cp -al "$current/conf/mime.types" "$stage/conf/mime.types"
cp "$input/libxquic.so" "$stage/lib/libxquic.so"
cp "$input/xplayer_tengine_service.sh" "$stage/bin/xplayer_tengine_service.sh"
chmod 0755 "$stage/bin/xplayer_tengine_service.sh"
reinjection_control=deadline
[[ "$scheduler" != "chorus" ]] || reinjection_control=chorus
sed \
    -e "s|@@REMOTE_ROOT@@|$root|g" \
    -e "s|@@MEDIA_ROOT@@|$media|g" \
    -e "s|@@MEDIA_4K_ROOT@@|$media_4k|g" \
    -e "s|@@CERTIFICATE@@|$cert|g" \
    -e "s|@@PRIVATE_KEY@@|$key|g" \
    -e "s|@@CANARY_PORT@@|$port|g" \
    -e "s|@@SCHEDULER@@|$scheduler|g" \
    -e "s|@@REINJECTION_CONTROL@@|$reinjection_control|g" \
    "$input/tengine-canary.conf.in" > "$stage/conf/tengine.conf"
sed \
    -e "s|@@REMOTE_ROOT@@|$root|g" \
    -e "s|@@MEDIA_ROOT@@|$media|g" \
    -e "s|@@MEDIA_4K_ROOT@@|$media_4k|g" \
    -e "s|@@CERTIFICATE@@|$cert|g" \
    -e "s|@@PRIVATE_KEY@@|$key|g" \
    -e "s|@@CANARY_PORT@@|$port|g" \
    "$input/tengine-tcp-fallback.conf.in" > "$stage/conf/tengine-tcp.conf"
ln -s "$media" "$stage/MEDIA_ROOT"
ln -s "$media_4k" "$stage/MEDIA_4K_ROOT"
printf '%s  %s\n' "$xquic_sha" "$stage/lib/libxquic.so" | sha256sum -c -
getcap "$stage/sbin/tengine" | grep -F 'cap_net_bind_service=ep' >/dev/null
LD_LIBRARY_PATH="$stage/lib" ldd "$stage/sbin/tengine" | grep -F 'not found' && exit 1 || true
LD_LIBRARY_PATH="$stage/lib" "$stage/sbin/tengine" -p "$stage/" -c conf/tengine.conf -t
LD_LIBRARY_PATH="$stage/lib" "$stage/sbin/tengine" -p "$stage/" -c conf/tengine-tcp.conf -t
cat > "$stage/BUILD-METADATA.txt" <<EOF
tengine_commit=$tengine_commit
build_host=Aliyun
tengine_binary_reused_from=$current
xquic_commit=$xquic_commit
libxquic_sha256=$xquic_sha
xquic_compiler_host=Devbox
devbox_source_uploaded=false
xplayer_logic_observability=true
android_fallback_ca_der_sha256=$app_ca_der_sha
canary_udp_port=$port
browser_tcp_port=$port
browser_alt_svc=h3=":$port"
process_topology=split-quic-udp-and-tcp-fallback
media_4k_root=$media_4k
scheduler=$scheduler
reinjection_control=$reinjection_control
low_port_capability=cap_net_bind_service=ep
EOF
mv "$stage" "$release"
old_target="$(readlink "$root/current")"
old_release="$current"
had_running=0
if TENGINE_ROOT="$root" "$root/xplayer_tengine_service.sh" status >/dev/null 2>&1; then
    had_running=1
    TENGINE_ROOT="$root" "$root/xplayer_tengine_service.sh" stop
fi
temporary_link="$root/.current.$release_id"
ln -s "releases/$release_id" "$temporary_link"
mv -Tf "$temporary_link" "$root/current"
cp "$release/bin/xplayer_tengine_service.sh" "$root/xplayer_tengine_service.sh"
chmod 0755 "$root/xplayer_tengine_service.sh"
if ! TENGINE_ROOT="$root" "$root/xplayer_tengine_service.sh" start; then
    TENGINE_ROOT="$root" "$root/xplayer_tengine_service.sh" stop || true
    rollback="$root/.current.rollback.$release_id"
    ln -s "$old_target" "$rollback"
    mv -Tf "$rollback" "$root/current"
    if [[ -x "$old_release/bin/xplayer_tengine_service.sh" ]]; then
        cp "$old_release/bin/xplayer_tengine_service.sh" "$root/xplayer_tengine_service.sh"
        chmod 0755 "$root/xplayer_tengine_service.sh"
    fi
    [[ "$had_running" == "0" ]] \
        || TENGINE_ROOT="$root" "$root/xplayer_tengine_service.sh" start || true
    exit 1
fi
TENGINE_ROOT="$root" "$root/xplayer_tengine_service.sh" health
printf 'Published runtime-only release: %s\n' "$release"
case "$root/.build/$release_id" in
    "$root/.build/"*) rm -rf -- "$root/.build/$release_id" ;;
    *) printf 'refusing to remove unexpected build path\n' >&2; exit 1 ;;
esac
RUNTIME_PUBLISH
    TARGET_HOST="$TARGET_HOST" REMOTE_ROOT="$REMOTE_ROOT" CANARY_PORT="$CANARY_PORT" \
        "$SCRIPT_DIR/verify_xplayer_tengine_canary.sh"
    printf '\nAliyun Tengine runtime update is running on UDP/TCP %s.\n' "$CANARY_PORT"
    exit 0
fi

ssh -o ConnectTimeout=15 "$TARGET_HOST" bash -s -- \
    "$REMOTE_ROOT" "$release_id" <<'PREPARE'
set -Eeuo pipefail
root="$1"; release_id="$2"
build="$root/.build/$release_id"
release="$root/releases/$release_id"
mkdir -p "$root/.build" "$root/releases" "$root/run" "$root/logs"
[[ ! -e "$build" && ! -e "$release" ]] || {
    printf 'release/build already exists: %s\n' "$release_id" >&2
    exit 1
}
mkdir -p "$build/input"
PREPARE

scp -p -o ConnectTimeout=15 \
    "$temp_dir/libxquic.so" \
    "$temp_dir/tengine-source.tar.gz" \
    "$temp_dir/tongsuo-source.tar.gz" \
    "$temp_dir/xquic-public-sdk.tar.gz" \
    "$temp_dir/tengine-xplayer.patch" \
    "$temp_dir/tengine-canary.conf.in" \
    "$temp_dir/tengine-tcp-fallback.conf.in" \
    "$temp_dir/xplayer_tengine_service.sh" \
    "$TARGET_HOST:$remote_build/input/"

reinjection_control=deadline
[[ "$SCHEDULER" != "chorus" ]] || reinjection_control=chorus

ssh -o ServerAliveInterval=30 -o ServerAliveCountMax=40 "$TARGET_HOST" \
    bash -s -- "$REMOTE_ROOT" "$release_id" "$MEDIA_ROOT" "$MEDIA_4K_ROOT" \
    "$CERTIFICATE" "$PRIVATE_KEY" "$CANARY_PORT" "$SCHEDULER" "$reinjection_control" \
    "$JOBS" "$TENGINE_SHA256" "$TONGSUO_SHA256" "$xquic_sha" \
    "$TENGINE_COMMIT" "$XQUIC_COMMIT" "$app_ca_der_sha" <<'BUILD_AND_PUBLISH'
set -Eeuo pipefail
root="$1"; release_id="$2"; media="$3"; media_4k="$4"; cert="$5"; key="$6"
port="$7"; scheduler="$8"; reinj_ctl="$9"; shift 9
jobs="$1"; tengine_sha="$2"; tongsuo_sha="$3"; xquic_sha="$4"
tengine_commit="$5"; xquic_commit="$6"; app_ca_der_sha="$7"
build="$root/.build/$release_id"
input="$build/input"
stage="$build/stage"
release="$root/releases/$release_id"
tengine_src="$build/tengine-src"
tongsuo_src="$build/tongsuo-src"
sdk="$build/xquic-sdk"

failure_note() {
    status=$?
    if [[ $status -ne 0 ]]; then
        printf 'Tengine build/deploy failed; diagnostics retained at %s\n' "$build" >&2
    fi
    exit "$status"
}
trap failure_note EXIT

printf '%s  %s\n' "$tengine_sha" "$input/tengine-source.tar.gz" | sha256sum -c -
printf '%s  %s\n' "$tongsuo_sha" "$input/tongsuo-source.tar.gz" | sha256sum -c -
printf '%s  %s\n' "$xquic_sha" "$input/libxquic.so" | sha256sum -c -

mkdir -p "$tengine_src" "$tongsuo_src" "$sdk" "$stage/lib"
tar -xzf "$input/tengine-source.tar.gz" -C "$tengine_src" --strip-components=1
tar -xzf "$input/tongsuo-source.tar.gz" -C "$tongsuo_src" --strip-components=1
tar -xzf "$input/xquic-public-sdk.tar.gz" -C "$sdk"
patch -d "$tengine_src" -p1 < "$input/tengine-xplayer.patch"
cp "$input/libxquic.so" "$stage/lib/libxquic.so"

(
    cd "$tengine_src"
    ./configure \
        --prefix=/ \
        --sbin-path=sbin/tengine \
        --modules-path=modules \
        --conf-path=conf/tengine.conf \
        --pid-path="$root/run/tengine.pid" \
        --error-log-path="$root/logs/error.log" \
        --http-log-path="$root/logs/access.log" \
        --with-http_ssl_module \
        --with-http_v2_module \
        --without-http_rewrite_module \
        --with-openssl="$tongsuo_src" \
        --with-openssl-opt='enable-ntls no-shared no-tests' \
        --with-xquic-inc="$sdk/include" \
        --with-xquic-lib="$stage/lib" \
        --with-xquic-rpath="$root/current/lib" \
        --add-module=modules/ngx_http_xquic_module
    make -j"$jobs"
    make DESTDIR="$stage" install
) >"$build/tengine-build.log" 2>&1

mkdir -p "$stage/conf" "$stage/bin" "$stage/logs" "$stage/run"
cp "$input/xplayer_tengine_service.sh" "$stage/bin/"
chmod 0755 "$stage/bin/xplayer_tengine_service.sh" "$stage/sbin/tengine"
sed \
    -e "s|@@REMOTE_ROOT@@|$root|g" \
    -e "s|@@MEDIA_ROOT@@|$media|g" \
    -e "s|@@MEDIA_4K_ROOT@@|$media_4k|g" \
    -e "s|@@CERTIFICATE@@|$cert|g" \
    -e "s|@@PRIVATE_KEY@@|$key|g" \
    -e "s|@@CANARY_PORT@@|$port|g" \
    -e "s|@@SCHEDULER@@|$scheduler|g" \
    -e "s|@@REINJECTION_CONTROL@@|$reinj_ctl|g" \
    "$input/tengine-canary.conf.in" > "$stage/conf/tengine.conf"
sed \
    -e "s|@@REMOTE_ROOT@@|$root|g" \
    -e "s|@@MEDIA_ROOT@@|$media|g" \
    -e "s|@@MEDIA_4K_ROOT@@|$media_4k|g" \
    -e "s|@@CERTIFICATE@@|$cert|g" \
    -e "s|@@PRIVATE_KEY@@|$key|g" \
    -e "s|@@CANARY_PORT@@|$port|g" \
    "$input/tengine-tcp-fallback.conf.in" > "$stage/conf/tengine-tcp.conf"
ln -s "$media" "$stage/MEDIA_ROOT"
ln -s "$media_4k" "$stage/MEDIA_4K_ROOT"

low_port_capability=not-required
if (( port < 1024 )); then
    sudo -n setcap cap_net_bind_service=ep "$stage/sbin/tengine"
    getcap "$stage/sbin/tengine" \
        | grep -E 'cap_net_bind_service(=|[^[:space:]]*,).*ep' >/dev/null || {
            printf 'Tengine did not retain CAP_NET_BIND_SERVICE\n' >&2
            exit 1
        }
    low_port_capability=cap_net_bind_service=ep
fi

cat > "$stage/BUILD-METADATA.txt" <<EOF
tengine_commit=$tengine_commit
tengine_source_sha256=$tengine_sha
tongsuo_version=8.4.0
tongsuo_source_sha256=$tongsuo_sha
xquic_commit=$xquic_commit
libxquic_sha256=$xquic_sha
xplayer_logic_observability=true
media_4k_root=$media_4k
android_fallback_ca_der_sha256=$app_ca_der_sha
xquic_compiler_host=Devbox
devbox_source_uploaded=false
build_host=Aliyun
canary_udp_port=$port
browser_tcp_port=$port
browser_alt_svc=h3=":$port"
process_topology=split-quic-udp-and-tcp-fallback
low_port_capability=$low_port_capability
scheduler=$scheduler
reinjection_control=$reinj_ctl
EOF
cp "$build/tengine-build.log" "$stage/tengine-build.log"

for symbol in xqc_chorus_scheduler_cb xqc_chorus_reinj_ctl_cb \
    xqc_h3_request_set_qoe_video_index xqc_h3_request_set_chorus_expected_time; do
    nm -D --defined-only "$stage/lib/libxquic.so" | awk '{print $3}' \
        | sed 's/@@.*//' | grep -Fx "$symbol" >/dev/null || {
            printf 'runtime SO lacks %s\n' "$symbol" >&2
            exit 1
        }
done
readelf -d "$stage/sbin/tengine" \
    | grep -F "$root/current/lib" >/dev/null || {
        printf 'Tengine RUNPATH does not point to the stable runtime lib directory\n' >&2
        exit 1
    }
LD_LIBRARY_PATH="$stage/lib" ldd "$stage/sbin/tengine" \
    | grep -F 'not found' && exit 1 || true
LD_LIBRARY_PATH="$stage/lib" "$stage/sbin/tengine" \
    -p "$stage/" -c conf/tengine.conf -t
LD_LIBRARY_PATH="$stage/lib" "$stage/sbin/tengine" \
    -p "$stage/" -c conf/tengine-tcp.conf -t

# Publish runtime only. Build sources were official inputs compiled on Aliyun;
# they are not copied into the immutable release.
mv "$stage" "$release"
if (( port < 1024 )); then
    getcap "$release/sbin/tengine" \
        | grep -E 'cap_net_bind_service(=|[^[:space:]]*,).*ep' >/dev/null || {
            printf 'published Tengine lost CAP_NET_BIND_SERVICE\n' >&2
            exit 1
        }
fi
old_target="$(readlink "$root/current" 2>/dev/null || true)"
old_release="$(readlink -f "$root/current" 2>/dev/null || true)"
had_running=0
if [[ -x "$root/xplayer_tengine_service.sh" ]] \
    && TENGINE_ROOT="$root" "$root/xplayer_tengine_service.sh" status >/dev/null 2>&1; then
    had_running=1
    TENGINE_ROOT="$root" "$root/xplayer_tengine_service.sh" stop
fi

temporary_link="$root/.current.$release_id"
ln -s "releases/$release_id" "$temporary_link"
mv -Tf "$temporary_link" "$root/current"
cp "$release/bin/xplayer_tengine_service.sh" "$root/xplayer_tengine_service.sh"
chmod 0755 "$root/xplayer_tengine_service.sh"

if ! TENGINE_ROOT="$root" "$root/xplayer_tengine_service.sh" start; then
    printf 'New canary failed; rolling current back to %s\n' "$old_target" >&2
    TENGINE_ROOT="$root" "$root/xplayer_tengine_service.sh" stop || true
    if [[ -n "$old_target" ]]; then
        rollback_link="$root/.current.rollback.$release_id"
        ln -s "$old_target" "$rollback_link"
        mv -Tf "$rollback_link" "$root/current"
        if [[ -x "$old_release/bin/xplayer_tengine_service.sh" ]]; then
            cp "$old_release/bin/xplayer_tengine_service.sh" "$root/xplayer_tengine_service.sh"
            chmod 0755 "$root/xplayer_tengine_service.sh"
        fi
        if [[ $had_running -eq 1 ]]; then
            TENGINE_ROOT="$root" "$root/xplayer_tengine_service.sh" start || true
        fi
    fi
    exit 1
fi

cron_tmp="$(mktemp)"
crontab -l 2>/dev/null \
    | grep -v 'xplayer-tengine-service-managed' > "$cron_tmp" || true
printf '@reboot TENGINE_ROOT=%s %s start # xplayer-tengine-service-managed\n' \
    "$root" "$root/xplayer_tengine_service.sh" >> "$cron_tmp"
printf '* * * * * TENGINE_ROOT=%s %s start >/dev/null 2>&1 # xplayer-tengine-service-managed\n' \
    "$root" "$root/xplayer_tengine_service.sh" >> "$cron_tmp"
crontab "$cron_tmp"
rm -f "$cron_tmp"

TENGINE_ROOT="$root" "$root/xplayer_tengine_service.sh" health
ss -lunp | grep -E ":${port}([^0-9]|$)" >/dev/null
ss -ltnp | grep -E ":${port}([^0-9]|$)" >/dev/null
printf 'Published canary release: %s\n' "$release"
case "$build" in
    "$root/.build/"*) rm -rf -- "$build" ;;
    *) printf 'refusing to remove unexpected build path: %s\n' "$build" >&2; exit 1 ;;
esac
trap - EXIT
BUILD_AND_PUBLISH

TARGET_HOST="$TARGET_HOST" REMOTE_ROOT="$REMOTE_ROOT" CANARY_PORT="$CANARY_PORT" \
    "$SCRIPT_DIR/verify_xplayer_tengine_canary.sh"

printf '\nAliyun Tengine is running as isolated QUIC UDP/%s and fallback TCP/%s processes.\n' \
    "$CANARY_PORT" "$CANARY_PORT"
printf 'Existing demo_server UDP/8443 and report TCP/8444 were not modified.\n'
printf 'Security group/firewall must allow inbound UDP/%s before phone testing.\n' "$CANARY_PORT"
