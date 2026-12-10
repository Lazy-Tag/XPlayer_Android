# Native 依赖

[中文](native-dependencies.md) | [English](../en/native-dependencies.md)

`native-deps.lock` 是 Android native 工具链和依赖版本的唯一事实来源。常规
Gradle 构建离线使用以下目录中的头文件和 ABI 产物：

```text
xquic/src/main/cpp/share_libs/
xquic/src/main/cpp/third_party/libxml2/
```

### 更新 libxml2

只有在升级锁定版本或刷新静态产物时运行：

```bash
ANDROID_NDK=/absolute/path/to/android-ndk \
  ./scripts/bootstrap_native_deps.sh
```

### 更新 XQUIC 与 BoringSSL

```bash
ANDROID_NDK=/absolute/path/to/android-ndk \
BORINGSSL_SOURCE=/path/to/clean/locked-boringssl \
  ./scripts/rebuild_xquic_android.sh
```

`BORINGSSL_SOURCE` 可省略；脚本会下载锁定 tag，并在构建前校验精确 commit。
Android compatibility patch 位于：

```text
scripts/patches/xquic-android-shared.patch
```

该 patch 只处理 shared-library link、Clang prototype 兼容和 public export list，
不改变拥塞控制、多路径、调度或重注入算法。

### 发布门禁

两个构建脚本都会：

- 构建 `arm64-v8a`、`armeabi-v7a` 和 `x86_64`；
- 在替换仓库产物前使用 staging 目录完成验证；
- 输出 SHA-256 manifest；
- 检查三 ABI 的 required symbols 和一致 symbol set；
- 检查 QoE、Copa 和 player public API；
- 检查 ELF `PT_LOAD` 的 16 KiB 对齐；
- 拒绝 header 与预编译 ABI 不匹配的最终链接。

常规 Gradle 构建不得隐式下载 native 依赖。发布前运行：

```bash
bash scripts/test_xplayer_host.sh
./gradlew :xquic:externalNativeBuildDebug :app:assembleDebug
```
