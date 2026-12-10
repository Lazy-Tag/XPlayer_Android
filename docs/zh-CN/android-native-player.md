# Android 原生播放器

[中文](android-native-player.md) | [English](../en/android-native-player.md)

### 架构

XPlayer 将网络、ABR、预加载、分配、滑动模型和 Reference QoE 计算保留在 C
核心中。Android 层负责实验编排、系统网络句柄、Media3 解码和用户交互。

```text
Android UI / test runner
        │
        ├── NetworkHandle updates
        ├── playback events
        └── native callbacks
        ▼
JNI session bridge
        ▼
native player core ── XQUIC HTTP/3 connection and streams
        │
        └── incremental SegmentStore
                    ▼
             Media3 DataSource
                    ▼
             DASH extractor / decoder / Surface
```

Media3 不直接访问远程 MPD 或视频文件，也不执行独立 ABR。所有媒体字节先由
native XQUIC 下载，再通过增量 SegmentStore 提供给 Media3。每次 response body
回调都会立即发布已经收到的字节；reader 不需要等待完整分片或 FIN。

视频和音频使用独立 H3 Range 请求。某个视频分片的下载决策成功发起后，native
才请求固定 AAC 表示，并将视频 SIDX 时间区间映射到所有重叠的音频 SIDX
reference，因此 AAC 边界漂移不会破坏同步。音频绕过视频 request queue、
inflight 计数、带宽估计、算法、QoE、waste 和缓存 telemetry；ABR 保留固定
6 个 action。标准服务端 Feed 的每个视频都使用精确 BBB 梯度；4K 服务端 Feed
的每个视频都使用另一套固定 UHD 六档梯度。Media3
将唯一音频表示作为 fixed track，并申请 audio focus 进行
有声播放。

### 两种播放模式

- **Seeded Simulation**：native consumer 使用固定 seed 和经验滑动分布执行
  reference 时序；屏幕渲染器只镜像 native 当前视频和播放进度，不向算法提交
  第二套播放状态。
- **Interactive Renderer**：Media3 播放时钟和真实用户事件驱动位置、首帧、
  buffering、seek 和 navigation；native 仍拥有下载、码率选择和 QoE 状态。

两种模式使用同一 playlist、SegmentStore 和解码链路。Seeded 模式保留 15 个
模型状态并播放前 10 个视频；前 10 个逻辑视频对应 playlist 中 10 个不同的
物理 MPD。

### Android 适配边界

`xquic/src/main/cpp/xplayer/upstream/` 是由 `UPSTREAM_COMMIT` 锁定的 player
快照。Android 适配遵循以下边界：

- 只使用公开的 XQUIC HTTP/3 accessor；
- 算法计时使用 monotonic clock，传给 XQUIC packet ingress 的时间使用与
  XQUIC 内部一致的 realtime clock；
- 通过本地 libev compatibility adapter 提供所需 event API；
- 使用独立的 `xplayer_config.h`，避免与 libev 的 `config.h` 冲突；
- consumer 可停止、可 join，永远不会调用 `exit()` 终止 Android 进程；
- MPD parser 使用锁定的 Android libxml2；
- JNI `jlong`、C `uint64_t` 和 NDK `net_handle_t` 全链路保留 64 位
  `NetworkHandle`。

命令行入口和上游测试入口保留用于来源追踪，但不会链接进 APK。上游许可证
保存在相邻的许可证文件中。

### 并发与生命周期

每个 session 有一个 owner event loop。网络更新、播放事件、取消和 QoE 更新
都按序投递到 owner loop。`stop`/`destroy` 的顺序保证：

1. 禁止新事件并请求 native 停止；
2. 唤醒所有等待 decision 或 SegmentStore 数据的线程；
3. 停止并 join worker/consumer；
4. 销毁 XQUIC engine 和 request；
5. 释放 player、MPD、视频和 JNI 引用。

播放 visit 使用单调 epoch。迟到的旧 epoch renderer 事件和 reader 不会污染新
页面；取消或失败的 partial body 也不会跨 epoch 复用。

### 网络与传输

客户端先通过 native HTTP/3 获取 feed，再建立媒体 session。一次 native
session 使用一个 authority 和一个 H3 connection；所有 MPD、初始化段和媒体
Range 必须共享 scheme、host 和 effective port。

Wi-Fi 与蜂窝 `NetworkHandle` 分别映射到 XQUIC 路径。多路径是否实际生效应
以 `socket_network_bind`、`path_create_applied`、`path_first_send` 和
`path_first_recv` 日志为准，不能只依据系统网络图标或握手成功判断。

### 日志与验证

```bash
ANDROID_SERIAL=<serial> ./scripts/capture_xplayer_logs.sh
bash scripts/test_xplayer_host.sh
./gradlew :app:testDebugUnitTest :app:assembleDebug
```

主要 Logcat 标签：

- `XPlayerUI`：测试、Activity 生命周期和交互；
- `XPlayerNetwork`：Android 网络回调、接口和 64 位 handle；
- `XPlayerMedia3`：prepare、状态、首帧、丢帧和 decoder error；
- `XPlayerBridge` / `XPlayerJNI`：session、epoch、callback 和 SegmentStore；
- `XPlayerNative`：provider、request、socket、path 和算法诊断。

日志会去除 header value、token、URI user info/query 和媒体负载。
