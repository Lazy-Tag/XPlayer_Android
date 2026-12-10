#!/bin/sh
set -eu

adb_bin=${ADB:-adb}
output=${1:-"xplayer-$(date '+%Y%m%d-%H%M%S').log"}

if ! command -v "$adb_bin" >/dev/null 2>&1; then
    echo "adb not found: $adb_bin (set ADB=/absolute/path/to/adb)" >&2
    exit 2
fi

echo "Capturing XPlayer logcat to $output"
echo "Press Ctrl-C to stop. Set ANDROID_SERIAL when more than one device is attached."

"$adb_bin" logcat -v threadtime \
    XPlayerUI:I \
    XPlayerNetwork:I \
    XPlayerMedia3:I \
    XPlayerBridge:I \
    XPlayerJNI:I \
    XPlayerNative:I \
    AndroidRuntime:E \
    '*:S' | tee "$output"
