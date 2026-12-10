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
    echo "ANDROID_NDK does not contain android.toolchain.cmake: $ANDROID_NDK" >&2
    exit 2
fi

cmake_bin=${CMAKE_BIN:-cmake}
curl_bin=${CURL_BIN:-curl}
ninja_bin=${NINJA_BIN:-ninja}
if ! command -v "$ninja_bin" >/dev/null 2>&1; then
    bundled_ninja=$(dirname "$(command -v "$cmake_bin")")/ninja
    if [ -x "$bundled_ninja" ]; then
        ninja_bin=$bundled_ninja
    else
        echo "ninja is required (set NINJA_BIN)" >&2
        exit 2
    fi
fi

bootstrap_root=${XPLAYER_BOOTSTRAP_ROOT:-"$(mktemp -d "${TMPDIR:-/tmp}/xplayer-native-deps.XXXXXX")"}
case "$bootstrap_root" in
    /|""|"${TMPDIR:-/tmp}")
        echo "refusing unsafe bootstrap directory: $bootstrap_root" >&2
        exit 2
        ;;
esac
mkdir -p "$bootstrap_root/src" "$bootstrap_root/build" "$bootstrap_root/stage"

libxml_archive="$bootstrap_root/src/libxml2-${LIBXML2_VERSION}.tar.xz"
libxml_url="https://download.gnome.org/sources/libxml2/2.15/libxml2-${LIBXML2_VERSION}.tar.xz"
if [ -n "${LIBXML2_ARCHIVE:-}" ]; then
    cp "$LIBXML2_ARCHIVE" "$libxml_archive"
else
    "$curl_bin" --fail --location --retry 5 --retry-all-errors \
        --output "$libxml_archive" "$libxml_url"
fi
actual_libxml_sha=$(shasum -a 256 "$libxml_archive" | awk '{print $1}')
if [ "$actual_libxml_sha" != "$LIBXML2_SHA256" ]; then
    echo "libxml2 checksum mismatch: $actual_libxml_sha" >&2
    exit 3
fi
tar -xf "$libxml_archive" -C "$bootstrap_root/src"

# Keep both compiler diagnostics and debug records portable across build hosts.
source_root_physical=$(CDPATH= cd -- "$bootstrap_root" && pwd -P)
ndk_root_physical=$(CDPATH= cd -- "$ANDROID_NDK" && pwd -P)
path_maps="-ffile-prefix-map=\"$bootstrap_root\"=/build/libxml2 -ffile-prefix-map=\"$source_root_physical\"=/build/libxml2"
path_maps="$path_maps -ffile-prefix-map=\"$ANDROID_NDK\"=/build/ndk -ffile-prefix-map=\"$ndk_root_physical\"=/build/ndk"

old_ifs=$IFS
IFS=,
set -- $ANDROID_ABIS
IFS=$old_ifs
for abi do
    build_dir="$bootstrap_root/build/libxml2-$abi"
    install_dir="$bootstrap_root/stage/libxml2/$abi"
    "$cmake_bin" -S "$bootstrap_root/src/libxml2-${LIBXML2_VERSION}" \
        -B "$build_dir" -G Ninja \
        -DCMAKE_C_FLAGS="${CFLAGS:-} $path_maps" \
        -DCMAKE_MAKE_PROGRAM="$ninja_bin" \
        -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI="$abi" \
        -DANDROID_PLATFORM="android-${ANDROID_API_LEVEL}" \
        -DANDROID_STL=c++_shared \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$install_dir" \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        -DBUILD_SHARED_LIBS=OFF \
        -DLIBXML2_WITH_ICONV=OFF \
        -DLIBXML2_WITH_ICU=OFF \
        -DLIBXML2_WITH_LZMA=OFF \
        -DLIBXML2_WITH_PYTHON=OFF \
        -DLIBXML2_WITH_ZLIB=OFF \
        -DLIBXML2_WITH_TESTS=OFF \
        -DLIBXML2_WITH_PROGRAMS=OFF \
        -DCMAKE_SHARED_LINKER_FLAGS="-Wl,-z,max-page-size=${ELF_MAX_PAGE_SIZE}" \
        -DCMAKE_MODULE_LINKER_FLAGS="-Wl,-z,max-page-size=${ELF_MAX_PAGE_SIZE}"
    "$cmake_bin" --build "$build_dir" --parallel
    "$cmake_bin" --install "$build_dir"
done

destination="$workspace_dir/xquic/src/main/cpp/third_party/libxml2"
mkdir -p "$destination"
for abi do
    mkdir -p "$destination/$abi"
    cp "$bootstrap_root/stage/libxml2/$abi/lib/libxml2.a" \
       "$destination/$abi/libxml2.a"
done
first_abi=${ANDROID_ABIS%%,*}
mkdir -p "$destination/include/libxml2"
cp -R "$bootstrap_root/stage/libxml2/$first_abi/include/libxml2/." \
      "$destination/include/libxml2/"
cp "$bootstrap_root/src/libxml2-${LIBXML2_VERSION}/Copyright" \
   "$destination/Copyright"

manifest="$destination/artifacts.sha256"
(
    cd "$destination"
    {
        echo "libxml2_version=$LIBXML2_VERSION"
        echo "libxml2_source_sha256=$LIBXML2_SHA256"
        echo "ndk_version=$ANDROID_NDK_VERSION"
        echo "android_api=$ANDROID_API_LEVEL"
        find . -type f ! -name artifacts.sha256 \
            | LC_ALL=C sort \
            | while IFS= read -r artifact; do
                  checksum=$(shasum -a 256 "$artifact" | awk '{print $1}')
                  printf '%s  %s\n' "$checksum" "${artifact#./}"
              done
    } > "$manifest"
)

echo "libxml2 Android artifacts installed in $destination"
echo "temporary bootstrap tree retained at $bootstrap_root"
echo "BoringSSL/xquic rebuilding is intentionally a separate verified step;"
echo "the final Android native link rejects missing public xquic symbols."
