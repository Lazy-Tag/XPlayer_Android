#!/usr/bin/env bash

set -Eeuo pipefail

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
REPO_ROOT="$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)"
SOURCE_HOST="${SOURCE_HOST:-builder.invalid}"
REFERENCE_DIR="${REFERENCE_DIR:-$REPO_ROOT/reference}"
TARGET_COMMIT="${TARGET_COMMIT:-aca19f9f56bf1340746236593da8828c767516a4}"
REMOTE_BUILD_ROOT="${REMOTE_BUILD_ROOT:-/srv/xplayer-build/xquic}"
ARTIFACT_DIR="${ARTIFACT_DIR:-$REPO_ROOT/build/tengine-xquic}"
JOBS="${JOBS:-8}"
TONGSUO_URL="https://github.com/Tongsuo-Project/Tongsuo/archive/refs/tags/8.4.0.tar.gz"
TONGSUO_SHA256="57c2741750a699bfbdaa1bbe44a5733e9c8fc65d086c210151cfbc2bbd6fc975"

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

usage() {
    cat <<'EOF'
Build the aca19f9 XPlayer libxquic.so on Devbox and pull only that shared
library back to the local build directory.

Usage:
  scripts/build_xplayer_tengine_xquic_on_devbox.sh

Devbox is only a compiler. The script uploads a clean git archive, the small
public/export/observability patches, a focused policy test, and the pinned Tongsuo archive to an
isolated scratch directory. It never reads Devbox's xquic checkout and never
copies a Devbox source tree to Aliyun.

Environment overrides:
  SOURCE_HOST       SSH alias (default: builder.invalid)
  REFERENCE_DIR     local clean/reference git checkout
  TARGET_COMMIT     xquic commit (locked by default to aca19f9...)
  REMOTE_BUILD_ROOT Devbox scratch root
  ARTIFACT_DIR      local output directory (default: build/tengine-xquic)
  JOBS              Devbox build parallelism (default: 8)
EOF
}

case "${1:-}" in
    "") ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown argument: $1" ;;
esac
[[ $# -le 1 ]] || die "too many arguments"

case "$SOURCE_HOST" in
    ""|*[!A-Za-z0-9_.@-]*) die "unsafe SOURCE_HOST: $SOURCE_HOST" ;;
esac
for path in "$REFERENCE_DIR" "$REMOTE_BUILD_ROOT" "$ARTIFACT_DIR"; do
    [[ "$path" == /* && "$path" != "/" ]] || die "unsafe absolute path: $path"
    case "/$path/" in *"/../"*|*"/./"*) die "dot segment in path: $path" ;; esac
done
[[ "$TARGET_COMMIT" =~ ^[0-9a-f]{40}$ ]] || die "TARGET_COMMIT must be a full SHA-1"
[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || die "JOBS must be positive"

for tool in curl git patch scp ssh shasum tar mktemp nm file; do
    command -v "$tool" >/dev/null 2>&1 || die "missing local command: $tool"
done
[[ -d "$REFERENCE_DIR/.git" ]] || die "REFERENCE_DIR is not a git checkout"
resolved_commit="$(git -C "$REFERENCE_DIR" rev-parse "$TARGET_COMMIT^{commit}")"
[[ "$resolved_commit" == "$TARGET_COMMIT" ]] || die "reference commit mismatch"

public_patch="$SCRIPT_DIR/tengine/patches/xquic-xplayer-public-api.patch"
exports_patch="$SCRIPT_DIR/tengine/patches/xquic-xplayer-exports.patch"
observability_patch="$SCRIPT_DIR/tengine/patches/xquic-xplayer-observability.patch"
logic_test="$SCRIPT_DIR/tengine/tests/xplayer_logic_unit_test.c"
[[ -s "$public_patch" && -s "$exports_patch" && -s "$observability_patch" \
    && -s "$logic_test" ]] || die "xquic patches/tests are missing"

temp_dir="$(mktemp -d "${TMPDIR:-/tmp}/xplayer-xquic-devbox.XXXXXX")"
trap 'rm -rf "$temp_dir"' EXIT
xquic_archive="$temp_dir/xquic-$TARGET_COMMIT.tar.gz"
tongsuo_archive="$temp_dir/tongsuo-8.4.0.tar.gz"

git -C "$REFERENCE_DIR" archive --format=tar.gz \
    --output="$xquic_archive" "$TARGET_COMMIT"
curl -fL --retry 4 --retry-delay 2 "$TONGSUO_URL" -o "$tongsuo_archive"
actual_tongsuo_sha="$(shasum -a 256 "$tongsuo_archive" | awk '{print $1}')"
[[ "$actual_tongsuo_sha" == "$TONGSUO_SHA256" ]] \
    || die "Tongsuo checksum mismatch: $actual_tongsuo_sha"

input_fingerprint="$({
    shasum -a 256 "$xquic_archive" "$tongsuo_archive" "$public_patch" "$exports_patch" \
        "$observability_patch" "$logic_test"
    printf '%s\n' "$TARGET_COMMIT"
} | shasum -a 256 | awk '{print $1}')"
build_id="${TARGET_COMMIT:0:12}-${input_fingerprint:0:12}-$(date -u '+%Y%m%dT%H%M%SZ')"
remote_dir="$REMOTE_BUILD_ROOT/$build_id"

printf 'Devbox compiler : %s\n' "$SOURCE_HOST"
printf 'Target commit   : %s\n' "$TARGET_COMMIT"
printf 'Remote scratch  : %s\n' "$remote_dir"
printf 'Local artifact  : %s/libxquic.so\n' "$ARTIFACT_DIR"

ssh -o ConnectTimeout=15 "$SOURCE_HOST" bash -s -- "$remote_dir" <<'PREPARE'
set -Eeuo pipefail
remote_dir="$1"
[[ "$remote_dir" == /* && "$remote_dir" != "/" && "/$remote_dir/" != *"/../"* && "/$remote_dir/" != *"/./"* ]] || {
    printf 'unsafe remote build directory: %s\n' "$remote_dir" >&2
    exit 1
}
if [[ -e "$remote_dir" ]]; then
    printf 'isolated build directory already exists: %s\n' "$remote_dir" >&2
    exit 1
fi
mkdir -p "$remote_dir/input"
PREPARE

scp -p -o ConnectTimeout=15 \
    "$xquic_archive" "$tongsuo_archive" "$public_patch" "$exports_patch" \
    "$observability_patch" "$logic_test" \
    "$SOURCE_HOST:$remote_dir/input/"

ssh -o ServerAliveInterval=30 -o ServerAliveCountMax=20 "$SOURCE_HOST" \
    bash -s -- "$remote_dir" "$TARGET_COMMIT" "$TONGSUO_SHA256" "$JOBS" <<'BUILD'
set -Eeuo pipefail
remote_dir="$1"
target_commit="$2"
tongsuo_sha="$3"
jobs="$4"

for tool in cmake gcc g++ make patch sha256sum tar file nm readelf; do
    command -v "$tool" >/dev/null 2>&1 || {
        printf 'missing Devbox build command: %s\n' "$tool" >&2
        exit 1
    }
done

cd "$remote_dir"
sha256sum input/tongsuo-8.4.0.tar.gz | grep -F "$tongsuo_sha" >/dev/null
mkdir source tongsuo
tar -xzf "input/xquic-$target_commit.tar.gz" -C source
tar -xzf input/tongsuo-8.4.0.tar.gz -C tongsuo --strip-components=1
patch -d source -p1 < input/xquic-xplayer-public-api.patch
patch -d source -p1 < input/xquic-xplayer-exports.patch
patch -d source -p1 < input/xquic-xplayer-observability.patch

gcc -std=c11 -Wall -Wextra -Werror -Isource -Isource/include \
    input/xplayer_logic_unit_test.c -o xplayer_logic_unit_test
./xplayer_logic_unit_test

(
    cd tongsuo
    ./config --prefix="$remote_dir/tongsuo-install" \
        enable-ntls no-shared no-tests -fPIC
    make -j"$jobs" build_libs
) >tongsuo-build.log 2>&1

cmake -S source -B build \
    -DCMAKE_BUILD_TYPE=Release \
    -DSSL_TYPE=babassl \
    -DSSL_PATH="$remote_dir/tongsuo" \
    -DXQC_ENABLE_TESTING=OFF \
    -DXQC_ENABLE_BBR2=ON \
    -DXQC_ENABLE_RENO=ON \
    -DXQC_ENABLE_COPA=ON \
    -DXQC_ENABLE_MP_INTEROP=OFF \
    -DXQC_ENABLE_UNLIMITED=OFF \
    >xquic-config.log 2>&1
cmake --build build --target xquic -- -j"$jobs" >xquic-build.log 2>&1

so="$remote_dir/build/libxquic.so"
[[ -s "$so" ]] || { printf 'libxquic.so was not built\n' >&2; exit 1; }
file "$so" | grep -F 'ELF 64-bit LSB shared object' >/dev/null
for symbol in \
    xqc_chorus_scheduler_cb \
    xqc_chorus_reinj_ctl_cb \
    xqc_h3_request_set_qoe_video_index \
    xqc_h3_request_set_chorus_expected_time \
    xqc_cubic_cb \
    xqc_h3_ctx_init; do
    nm -D --defined-only "$so" | awk '{print $3}' \
        | sed 's/@@.*//' | grep -Fx "$symbol" >/dev/null || {
            printf 'required dynamic symbol missing: %s\n' "$symbol" >&2
            exit 1
        }
done
if readelf -d "$so" | grep -E 'RPATH|RUNPATH' >/dev/null; then
    printf 'libxquic.so unexpectedly contains RPATH/RUNPATH\n' >&2
    exit 1
fi
sha256sum "$so" > libxquic.so.sha256
file "$so"
cat libxquic.so.sha256
BUILD

mkdir -p "$ARTIFACT_DIR"
local_tmp="$ARTIFACT_DIR/.libxquic.so.$build_id.tmp"
scp -p -o ConnectTimeout=15 "$SOURCE_HOST:$remote_dir/build/libxquic.so" "$local_tmp"
remote_sha="$(ssh -o ConnectTimeout=15 "$SOURCE_HOST" \
    sha256sum "$remote_dir/build/libxquic.so" | awk '{print $1}')"
local_sha="$(shasum -a 256 "$local_tmp" | awk '{print $1}')"
[[ "$local_sha" == "$remote_sha" ]] || die "SO checksum changed in transit"
mv "$local_tmp" "$ARTIFACT_DIR/libxquic.so"

for symbol in xqc_chorus_scheduler_cb xqc_chorus_reinj_ctl_cb \
    xqc_h3_request_set_qoe_video_index xqc_h3_request_set_chorus_expected_time; do
    nm -gU "$ARTIFACT_DIR/libxquic.so" 2>/dev/null | grep -F "$symbol" >/dev/null \
        || nm -D --defined-only "$ARTIFACT_DIR/libxquic.so" \
            | grep -F "$symbol" >/dev/null \
        || die "pulled SO lacks $symbol"
done

printf '%s  libxquic.so\n' "$local_sha" > "$ARTIFACT_DIR/SHA256SUMS"
printf '%s\n' \
    "xquic_commit=$TARGET_COMMIT" \
    "tongsuo_version=8.4.0" \
    "tongsuo_source_sha256=$TONGSUO_SHA256" \
    "input_fingerprint=$input_fingerprint" \
    "xplayer_logic_observability=true" \
    "xplayer_logic_unit_test=passed" \
    "libxquic_sha256=$local_sha" \
    "compiler_host=$SOURCE_HOST" \
    > "$ARTIFACT_DIR/BUILD-METADATA.txt"

printf '\nDevbox build verified. Only the following compiler output was pulled:\n'
printf '  %s\n' "$ARTIFACT_DIR/libxquic.so"
printf '  sha256=%s\n' "$local_sha"
printf 'No Devbox source is part of the Aliyun deployment payload.\n'
