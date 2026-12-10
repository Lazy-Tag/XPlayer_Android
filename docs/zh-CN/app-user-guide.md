# XPlayer APP 使用手册

[中文](app-user-guide.md) | [English](../en/app-user-guide.md)

本文说明 Android APP 面向测试参与者的使用方法。服务部署、媒体格式、native
实现和报告接收器运维请分别参考其他 XPlayer 文档。

## 开始前检查

- 在 Android 6.0（API 23）或更高版本设备上安装当前 XPlayer APK。
- 确认媒体服务的 UDP/443 可达；测试播放器的 feed 和媒体都不会回退到 TCP。
- 多路径实验应在开始前同时开启 Wi-Fi 和蜂窝数据。是否真正使用两条路径要
  以 Logcat 的 path bind/send/recv 日志为准，不能只看系统网络图标。
- 一轮测试期间尽量保持 APP 在前台。需要更改网络或实验配置时，先使用
  **停止并初始化**。

## 首页配置

### 播放模式

- **Seed simulation**：native consumer 按 reference 时序和采样出的滑动行为
  运行；屏幕会真实解码视频，但 renderer 只镜像仿真状态，不会向算法提交
  第二套播放时钟。
- **Interactive video**：参与者可以竖向滑动、点击暂停/继续、拖动进度以及
  长按 2 倍速；真实 renderer 事件会驱动 native 播放状态。

选定的播放模式在整个多轮测试期间保持不变。

### Playlist 服务

APP 只保存一个 feed 服务地址，不在客户端保存每个视频的 MPD 清单。

- **IP/域名:端口**：HTTPS authority，例如 `media.example.com:443`。
- **Playlist 路径**：feed API 路径，通常为 `/v1/xplayer/feed`。
- **使用 4K 视频源**：勾选后同时切换到独立的
  `https://media.invalid/v1/xplayer/feed-4k`；不勾选时继续使用原标准 feed。
  4K 模式还会在启动前检查 10 个视频是否都提供 4K 档。

每个算法组开始时，XPlayer 都会通过 native HTTP/3 重新获取 playlist。feed
返回的 MPD 和媒体 URL 必须使用 native session 可接受的同一 authority。

### 主观评分

**主观评分（1–10 分）** 默认关闭，此时不弹评分框，客观 QoE 仍会自动保存
和上传。需要收集评分时手动勾选；每个算法组自然播放完成后都会弹出评分框。

### 测试轮数

在 **测试轮数** 中填写 1–100。这里“一轮”表示：

1. XPlayer 自动生成一个新的非负 Seed；
2. 首页勾选的算法组共用这个 Seed；
3. 所选算法以随机、盲测顺序各运行一次；
4. 所选组全部完成后，下一轮再生成一个不同的 Seed。

同一运行中的多轮测试不会重复 Seed。首页显示的 **当前 Seed** 用于诊断和
复现，不需要手动输入。

## 执行多轮测试

1. 选择播放模式。
2. 检查 Playlist 服务的 authority 和路径。
3. 只有需要独立 4K feed 时才勾选 **使用 4K 视频源**。
4. 在 **测试算法组** 中至少勾选一组；只测试 Amphi 时仅保留 Amphi。
5. 选择是否启用主观评分。
6. 填写需要执行的测试轮数。
7. 点击 **开始测试**。

进度栏会同时区分“轮”和“本轮算法组”，例如：

```text
测试进度：第 2 / 5 轮 · 本轮 3 / 4 组
```

参与者界面不会显示当前算法名称或随机顺序。每个算法组都有独立的播放
session 和报告 `runId`；同一轮的所选组共享一个 Seed 和 round `testId`。
campaign ID 与轮次后缀可以让服务端区分不同 Seed 的报告。

每组播放完成后：

- 启用评分时，先选择 1–10 分，再点击 **提交**；
- 禁用评分时，客观 QoE 会立即暂存到当前轮；
- 最后一组之前的结果只暂存在当前轮的内存缓冲区，不进入上传队列；
- 所选组全部完成后，对应报告作为一个原子批次写入 APP 私有 outbox，之后才允许
  发起网络上传；
- XPlayer 会自动初始化随机顺序中的下一个算法。

最后一组结束后，APP 会自动进入下一轮。只有全部配置轮数完成，或用户点击
**停止并初始化** 时，多轮测试才会停止。如果在所选组完成前停止、
重置、失败或 Activity 被销毁，本轮已经暂存的其他组结果会全部丢弃；
**主动上传** 也无法上传这些未完成轮次的内存结果。

## 播放与状态控件

- **QUIC · UDP/443**：当前媒体链路是 native HTTP/3/QUIC。
- 每个算法组都会重新发起 QUIC feed 请求并新建 native QUIC session。如果
  15 秒内仍未收到 native metadata ready，APP 会销毁这次尝试，使用同一算法
  和同一 Seed 重试；连续 5 次失败后取消整个 campaign，并丢弃未完成轮次，
  全程不会启动 TCP 媒体回退。每次失败都会在测试页面和诊断日志中打印当前
  `N/5` 次数。
- **总网速**：native XPlayer 核心估计的所有路径总带宽，不是 Android 系统
  显示的 Wi-Fi 链路速率。
- **Video / Stats**：在无遮挡视频和精简播放/QoE 浮层之间切换。
- **停止并初始化**：取消当前算法组以及本 campaign 尚未执行的所有组和轮次，
  同时关闭等待中的重试、网络监听、renderer、native session 和 UI 状态，
  回到可重新开始的首页。合法的测试轮数会保留，下次开始时重新生成 Seed。
- **主动上传**：立即触发 outbox 中所有待上传报告的重试，不会中断播放。
- **远程 QoE / Waste 统计**：从报告服务端读取聚合结果。默认统计服务端保留的
  全部报告；可选最近 1、6、24、72、168 小时，也可用两个“距现在多少小时”
  的整数边界自定义区间，区间长度至少为 1 小时。

统计对话框按 Dashlet、DeLoad、Gamora、Amphi 分成四个紧凑区块。每组首先
突出平均 QoE 和 Waste Rate，随后只显示便于比较 QoE 的四个重点子项：平均
码率、Rebuffer、TTFF 和 Switch penalty；算法标题只显示一次有效样本数/报告
数。服务端仍保留完整聚合字段供离线分析，但参与者界面不再显示 VMAF、字节
计数和内部时长。历史 TCP fallback 报告仍计入历史报告数量，但不会作为
native QUIC 算法指标参与平均；当前测试流程不会再生成这类报告。

测试期间打开 **Stats** 后，解码视频下方的独立面板会显示一个紧凑的三视频
缓存窗口，不会遮挡视频：当前视频、后一个视频和后两个视频。每个 chunk 保留
native 上报的下载/缓存状态和码率颜色。同一区域还会显示当前视频 TTFF、本轮
累计 TTFF，以及最终报告口径的
TTFF 均值；第一帧尚未到达时会明确标记为“等待首帧”。

## 报告与评分规则

每个自然完成的算法组都会在内存中产生客观 QoE 报告。主观评分是在开始
campaign 前统一选择的可选项；一旦启用，评分框不会预选默认分数，必须先点选
1–10 中的一个分值，**提交** 按钮才可用。只有一轮所选组全部完成，报告才整体
具备上传资格；未完成轮次不会持久化，也不会上传部分算法结果。

报告上传使用 HTTPS/TCP，与只走 QUIC 的媒体传输相互独立。因此 TCP 报告上传
不代表媒体发生了 TCP fallback。上传失败的报告会保留在 APP 私有 outbox，
并在下次启动或点击 **主动上传** 时重试。

## 常见问题

### 点击开始后提示配置错误

- 测试轮数必须是 1–100 的整数。
- 服务端字段必须是合法 authority，Playlist 字段必须是合法绝对路径。
- 如果上一 session 没有恢复到空闲首页，点击 **停止并初始化** 后再试。

### QUIC 连续重试 5 次后退出

- 检查云安全组、主机防火墙、负载均衡和 NAT 是否开放的是 UDP/443，而不仅
  是 TCP/443。
- 检查证书、QUIC listener、feed route 与媒体 authority 是否和首页配置一致。
- 在 Logcat 中查找 `handshake_finished`、`request_complete`、
  `path_first_send` 和 `path_first_recv`。
- 每次尝试保持同一算法和 Seed，但会重新创建 feed 请求、run/session ID 和
  native QUIC session；第 5 次失败后不会再发起 TCP 媒体请求。

### 视频卡顿或黑屏

- 查看 `XPlayerMedia3` 中的 decoder、format、dropped-frame 和 stall 事件。
- 在 `XPlayerNative` 中按同一 video/chunk 串联 decision、request start、
  response body、transfer complete 和 representation 日志。
- 检查每个 DASH Range 响应是否严格返回请求的字节范围，以及所有码率档位的
  segment timeline 是否兼容。

### 提交按钮不可点击

先点选 1–10 分中的一行；未选择分数时 **提交** 会保持禁用。如不需要评分，
应在开始测试前取消勾选主观评分。

### 服务端没有收到报告

- 点击 **主动上传**，并查看 `XPlayerBridge` / `XPlayerUI` 日志。
- 检查报告 health endpoint 和 TLS 证书。
- 接收器按服务端接收日期存储报告；具体路径和检查命令见报告文档。

## 收集诊断日志

连接一台 Android 设备后执行：

```bash
ANDROID_SERIAL=<serial> ./scripts/capture_xplayer_logs.sh
```

主要标签为 `XPlayerUI`、`XPlayerNetwork`、`XPlayerMedia3`、
`XPlayerBridge`、`XPlayerJNI` 和 `XPlayerNative`。日志会主动隐藏认证 header
值、URL 凭据/query 和媒体字节。

报告字段参见 [QoE、评分与报告](reporting.md)，架构和多路径验收参见
[Android 原生播放器](android-native-player.md)。
