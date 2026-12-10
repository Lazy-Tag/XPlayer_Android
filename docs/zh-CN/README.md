# XPlayer

[中文](README.md) | [English](../../README.md)

XPlayer 是一个面向移动端多路径短视频实验的 Android 播放器。媒体 feed、
DASH 清单、初始化段和视频分片优先通过 native XQUIC 的 HTTP/3/QUIC 链路
获取；Media3 仅负责 DASH/fMP4 提取、解码和屏幕渲染，不会建立第二套媒体
下载链路。

## 功能

- 包含彼此隔离的标准/4K 视频源、10 个真实短视频、每个 Feed 固定的六档码率梯度、固定 128 kbps AAC
  音频和 2 秒 DASH 分片；音频请求不参与视频 ABR、预加载、带宽估计或 QoE；
- 支持在首页任选 Dashlet、DeLoad、Gamora、Amphi 中至少一组并配置多轮测试；
  每轮生成新 seed，并以盲测随机顺序各运行一次所选算法；
- Seeded Simulation 和 Interactive Renderer 均使用真实视频解码；
- 可将 Android Wi-Fi 与蜂窝网络分别绑定到 XQUIC 多路径；
- feed 与媒体只使用 HTTP/3/QUIC（UDP/443）；同一算法和 Seed 最多新建 5 次
  QUIC 尝试；
- 上传与 reference `xqc_log_qoe()` 同口径的 QoE 明细和可选的 1–10 分
  主观体验评分；
- 显示测试进度、当前传输协议和 XPlayer 估计的总带宽。

## 构建与测试

构建使用 JDK 17、SDK Platform 34、Build Tools 35.0.0、NDK 27.2.12479018 和 SDK CMake 3.31.6。仓库包含受控
的三 ABI native 依赖，常规 Gradle 构建不需要临时下载或重编 XQUIC。

```bash
./gradlew :app:testDebugUnitTest :app:assembleDebug
bash scripts/test_xplayer_host.sh
python3 scripts/test_xplayer_report_server.py
```

调试 APK 输出到：

```text
app/build/outputs/apk/debug/app-debug.apk
```

可通过 Gradle 属性配置服务地址：

```bash
./gradlew :app:assembleDebug \
  -PxplayerFeedEndpoint=https://media.example.com/v1/xplayer/feed \
  -Pxplayer4kFeedEndpoint=https://media.example.com/v1/xplayer/feed-4k \
  -PxplayerReportUrl=https://media.example.com/v1/xplayer/report
```

如服务端需要租户或客户端标识，可用 Gradle 属性 `xplayerTenantId` 和 `xplayerClientId` 设置；默认不添加这两个媒体请求头。

默认域名为保留占位符。实际实验需配置上述三个端点，可将它们写入项目的 `local.properties`。同名 Gradle 属性优先。报告上传默认使用系统信任库。私有 CA 部署可用 `-PxplayerDeploymentRes` 指定项目外的 Android 资源目录，在其中提供限定到实际域名的 `xml/network_security_config.xml` 和 `raw/` 下的公有证书。

媒体服务需要开放 UDP/443。Android 测试播放器不会为 feed 或媒体回退到 TCP；
浏览器、管理接口和报告上传仍可独立使用 TCP/443。APK 只持久配置 feed API，
不保存逐视频 MPD 列表；每个算法组的每次连接尝试都会动态获取 feed，校验后
仅在本次运行内存中使用。

## 诊断

连接 Android 设备后，可抓取已脱敏的跨层日志：

```bash
ANDROID_SERIAL=<serial> ./scripts/capture_xplayer_logs.sh
```

主要 Logcat 标签为 `XPlayerUI`、`XPlayerNetwork`、`XPlayerMedia3`、
`XPlayerBridge`、`XPlayerJNI` 和 `XPlayerNative`。日志不会输出认证 header、
URI 查询参数或媒体负载。

## 文档

- [APP 使用手册](app-user-guide.md)
- [Android native 播放器](android-native-player.md)
- [Playlist 与媒体格式](playlist.md)
- [Gamora Android 模型](gamora-android.md)
- [QoE、评分与结果上报](reporting.md)
- [Tengine 部署与运维](tengine-deployment.md)
- [Native 依赖](native-dependencies.md)

## 上游项目

XPlayer 基于 [TekiXquic](https://github.com/yangqingyuan/TekiXquic) 的 Android
QUIC SDK，并使用 [Alibaba XQUIC](https://github.com/alibaba/xquic)。第三方
代码及其许可证保留在对应源码和许可证文件中。
