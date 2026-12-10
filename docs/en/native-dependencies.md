# Native Dependencies

English | [中文](../zh-CN/native-dependencies.md)

`native-deps.lock` is the single source of truth for the Android native
toolchain and dependency versions. Normal Gradle builds consume headers and
ABI artifacts offline from:

```text
xquic/src/main/cpp/share_libs/
xquic/src/main/cpp/third_party/libxml2/
```

### Refresh libxml2

Run this only when upgrading the lock or regenerating static artifacts:

```bash
ANDROID_NDK=/absolute/path/to/android-ndk \
  ./scripts/bootstrap_native_deps.sh
```

### Refresh XQUIC and BoringSSL

```bash
ANDROID_NDK=/absolute/path/to/android-ndk \
BORINGSSL_SOURCE=/path/to/clean/locked-boringssl \
  ./scripts/rebuild_xquic_android.sh
```

`BORINGSSL_SOURCE` is optional. Without it, the script downloads the locked
tag and verifies the exact commit before building. The Android compatibility
patch is stored at:

```text
scripts/patches/xquic-android-shared.patch
```

The patch is limited to shared-library linking, Clang prototype compatibility,
and the public export list. It does not change congestion control, multipath,
scheduling, or reinjection algorithms.

### Release gates

Both dependency scripts:

- build `arm64-v8a`, `armeabi-v7a`, and `x86_64`;
- verify staged outputs before replacing repository artifacts;
- produce SHA-256 manifests;
- enforce required symbols and identical ABI symbol sets;
- check QoE, Copa, and public player APIs;
- verify 16 KiB ELF `PT_LOAD` alignment;
- reject final links when headers and prebuilt ABIs do not match.

A normal Gradle build must never download native dependencies implicitly. Run
the following gates before a release:

```bash
bash scripts/test_xplayer_host.sh
./gradlew :xquic:externalNativeBuildDebug :app:assembleDebug
```
