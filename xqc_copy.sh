#!/bin/sh
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SHARE_LIBS="$SCRIPT_DIR/xquic/src/main/cpp/share_libs"
SOURCE_HOST=${SOURCE_HOST:-builder.invalid}
DEVBOX_ROOT=${DEVBOX_ROOT:-/srv/src/xquic-mptack}

scp "$SOURCE_HOST:$DEVBOX_ROOT/android_build/arm64-v8a/libxquic.so" \
  "$SHARE_LIBS/arm64-v8a/"
scp "$SOURCE_HOST:$DEVBOX_ROOT/android_build/armeabi-v7a/libxquic.so" \
  "$SHARE_LIBS/armeabi-v7a/"
scp -r "$SOURCE_HOST:$DEVBOX_ROOT/include/xquic" "$SHARE_LIBS/include/"
