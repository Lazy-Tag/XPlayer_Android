#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
workspace_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)

# shellcheck disable=SC1091
. "$workspace_dir/native-deps.lock"

if [ -z "${ANDROID_NDK:-}" ]; then
    echo "ANDROID_NDK must point to Android NDK ${ANDROID_NDK_VERSION}" >&2
    exit 2
fi
if [ ! -f "$ANDROID_NDK/build/cmake/android.toolchain.cmake" ]; then
    echo "invalid ANDROID_NDK: $ANDROID_NDK" >&2
    exit 2
fi

cmake_bin=${CMAKE_BIN:-cmake}
git_bin=${GIT_BIN:-git}
build_jobs=${BUILD_JOBS:-8}
ninja_bin=${NINJA_BIN:-}
if [ -z "$ninja_bin" ]; then
    if command -v ninja >/dev/null 2>&1; then
        ninja_bin=$(command -v ninja)
    elif [ -x "${ANDROID_HOME:-}/cmake/3.31.6/bin/ninja" ]; then
        ninja_bin="$ANDROID_HOME/cmake/3.31.6/bin/ninja"
    else
        echo "ninja is required (set NINJA_BIN)" >&2
        exit 2
    fi
fi

toolchain_root="$ANDROID_NDK/toolchains/llvm/prebuilt"
toolchain_bin=$(find "$toolchain_root" -mindepth 2 -maxdepth 2 -type d -name bin | head -n 1)
if [ -z "$toolchain_bin" ] || [ ! -x "$toolchain_bin/llvm-nm" ]; then
    echo "NDK LLVM tools not found under $toolchain_root" >&2
    exit 2
fi

reference_dir="$workspace_dir/reference"
if [ ! -d "$reference_dir/.git" ]; then
    echo "reference checkout is required at $reference_dir" >&2
    exit 2
fi
"$git_bin" -C "$reference_dir" cat-file -e "${REFERENCE_COMMIT}^{commit}"

build_root=${XPLAYER_XQUIC_BUILD_ROOT:-"$(mktemp -d "${TMPDIR:-/tmp}/teki-xquic.XXXXXX")"}
case "$build_root" in
    /|""|"${TMPDIR:-/tmp}")
        echo "refusing unsafe build directory: $build_root" >&2
        exit 2
        ;;
esac
if [ -e "$build_root/source" ] || [ -e "$build_root/build" ]; then
    echo "build directory must be fresh: $build_root" >&2
    exit 2
fi
mkdir -p "$build_root/source" "$build_root/build" "$build_root/stage"

if [ -n "${BORINGSSL_SOURCE:-}" ]; then
    boringssl_source=$(CDPATH= cd -- "$BORINGSSL_SOURCE" && pwd)
else
    boringssl_source="$build_root/source/boringssl"
    "$git_bin" clone --depth 1 --branch "$BORINGSSL_TAG" \
        https://boringssl.googlesource.com/boringssl "$boringssl_source"
fi
actual_boringssl_commit=$("$git_bin" -C "$boringssl_source" rev-parse HEAD)
if [ "$actual_boringssl_commit" != "$BORINGSSL_COMMIT" ]; then
    echo "BoringSSL commit mismatch: $actual_boringssl_commit" >&2
    exit 3
fi
if ! "$git_bin" -C "$boringssl_source" diff --quiet --ignore-submodules -- || \
   ! "$git_bin" -C "$boringssl_source" diff --cached --quiet --ignore-submodules --; then
    echo "BoringSSL source has local changes: $boringssl_source" >&2
    exit 3
fi

xquic_archive="$build_root/source/xquic-${REFERENCE_COMMIT}.tar"
xquic_source="$build_root/source/xquic"
"$git_bin" -C "$reference_dir" archive "$REFERENCE_COMMIT" --output="$xquic_archive"
mkdir -p "$xquic_source"
tar -xf "$xquic_archive" -C "$xquic_source"
"$git_bin" -C "$xquic_source" apply \
    "$script_dir/patches/xquic-android-shared.patch"

old_ifs=$IFS
IFS=,
set -- $ANDROID_ABIS
IFS=$old_ifs

first_symbols=
for abi do
    boringssl_build="$build_root/build/boringssl-$abi"
    "$cmake_bin" -S "$boringssl_source" -B "$boringssl_build" -G Ninja \
        -DCMAKE_MAKE_PROGRAM="$ninja_bin" \
        -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI="$abi" \
        -DANDROID_PLATFORM="android-${ANDROID_API_LEVEL}" \
        -DANDROID_STL=c++_shared \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        -DBUILD_SHARED_LIBS=OFF \
        -DBUILD_TESTING=OFF
    "$cmake_bin" --build "$boringssl_build" \
        --target crypto ssl --parallel "$build_jobs"

    xquic_build="$build_root/build/xquic-$abi"
    ssl_libs="$boringssl_build/libssl.a;$boringssl_build/libcrypto.a"
    "$cmake_bin" -S "$xquic_source" -B "$xquic_build" -G Ninja \
        -DCMAKE_MAKE_PROGRAM="$ninja_bin" \
        -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI="$abi" \
        -DANDROID_PLATFORM="android-${ANDROID_API_LEVEL}" \
        -DANDROID_STL=c++_shared \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        -DSSL_TYPE=boringssl \
        -DSSL_INC_PATH="$boringssl_source/include" \
        -DSSL_LIB_PATH="$ssl_libs" \
        -DXQC_ENABLE_RENO=ON \
        -DXQC_ENABLE_BBR2=ON \
        -DXQC_ENABLE_COPA=ON \
        -DXQC_ENABLE_MP_INTEROP=OFF \
        -DXQC_ENABLE_UNLIMITED=OFF \
        -DXQC_COMPAT_GENERATE_SR_PKT=ON \
        -DCMAKE_SHARED_LINKER_FLAGS="-Wl,--undefined-version,-z,max-page-size=${ELF_MAX_PAGE_SIZE}"
    "$cmake_bin" --build "$xquic_build" \
        --target xquic --parallel "$build_jobs"

    staged_abi="$build_root/stage/$abi"
    mkdir -p "$staged_abi"
    cp "$xquic_build/libxquic.so" "$staged_abi/libxquic.so"
    "$toolchain_bin/llvm-strip" --strip-unneeded "$staged_abi/libxquic.so"

    for required_symbol in \
        xqc_copa_cb \
        xqc_deadline_reinj_ctl_cb \
        xqc_ecf_scheduler_cb \
        xqc_get_bandwidth \
        xqc_h3_conn_get_xqc_conn \
        xqc_h3_conn_update_qoe \
        xqc_h3_request_update_settings \
        xqc_h3_stream_id
    do
        if ! "$toolchain_bin/llvm-nm" -D --defined-only "$staged_abi/libxquic.so" \
            | awk '{print $3}' | sed 's/@@.*//' | grep -Fxq "$required_symbol"; then
            echo "$abi is missing required symbol: $required_symbol" >&2
            exit 4
        fi
    done

    alignments=$("$toolchain_bin/llvm-readelf" --program-headers \
        "$staged_abi/libxquic.so" | awk '/LOAD/{print $NF}' | LC_ALL=C sort -u)
    if [ "$alignments" != "0x4000" ]; then
        echo "$abi has unexpected PT_LOAD alignment(s): $alignments" >&2
        exit 4
    fi

    symbols="$build_root/stage/$abi.symbols"
    "$toolchain_bin/llvm-nm" -D --defined-only "$staged_abi/libxquic.so" \
        | awk '{print $3}' | sed 's/@@.*//' | LC_ALL=C sort > "$symbols"
    if [ -z "$first_symbols" ]; then
        first_symbols=$symbols
    elif ! cmp "$first_symbols" "$symbols"; then
        echo "exported symbol set differs for $abi" >&2
        exit 4
    fi
done

destination="$workspace_dir/xquic/src/main/cpp/share_libs"
for abi do
    mkdir -p "$destination/$abi"
    cp "$build_root/stage/$abi/libxquic.so" "$destination/$abi/libxquic.so"
done
mkdir -p "$destination/include/xquic"
for header in xqc_configure.h xqc_errno.h xqc_http3.h xquic.h xquic_typedef.h; do
    cp "$xquic_source/include/xquic/$header" "$destination/include/xquic/$header"
done
cp "$boringssl_source/LICENSE" "$destination/BORINGSSL-LICENSE"

manifest="$destination/xquic-artifacts.sha256"
(
    cd "$destination"
    {
        echo "reference_commit=$REFERENCE_COMMIT"
        echo "boringssl_tag=$BORINGSSL_TAG"
        echo "boringssl_commit=$BORINGSSL_COMMIT"
        echo "ndk_version=$ANDROID_NDK_VERSION"
        echo "android_api=$ANDROID_API_LEVEL"
        echo "xqc_enable_copa=ON"
        echo "xqc_enable_mp_interop=OFF"
        echo "elf_max_page_size=$ELF_MAX_PAGE_SIZE"
        find BORINGSSL-LICENSE armeabi-v7a arm64-v8a x86_64 include/xquic -type f \
            | LC_ALL=C sort \
            | while IFS= read -r artifact; do
                  shasum -a 256 "$artifact"
              done
    } > "$manifest"
)

echo "verified xquic Android artifacts installed in $destination"
echo "temporary build tree retained at $build_root"
