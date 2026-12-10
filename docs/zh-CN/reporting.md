# QoE、评分与报告

[中文](reporting.md) | [English](../en/reporting.md)

### 测试与评分流程

一个 campaign 可配置 1–100 轮测试，并在首页从 Dashlet、DeLoad、Gamora 和
Amphi 中选择至少一组。每轮生成一个新的非负 seed，所选算法在该 seed 下按
随机顺序各运行一次。参与者界面显示当前轮次和动态的组数进度，但不显示算法
名称或随机顺序。同一轮报告共享带轮次后缀的 `testId`，每组使用独立 `runId`，并携带：

- `testGroupIndex` 和实际的 `testGroupCount`；
- `randomizedAlgorithmOrder`；
- 完整的运行配置和传输模式；
- `subjectiveRatingEnabled`。

一轮所选组完成后，APP 会自动使用不同 seed 创建下一轮，直到配置的 campaign
轮数全部完成。

启用主观评分时，每组自然播放结束后选择 1–10 分。禁用时不弹评分框，
`rating` 为 JSON `null`，但相同的客观 QoE、下载和卡顿数据仍会保存。最后一组
之前的报告只进入当前轮的内存累积器，不具备上传资格。最后一组会校验共同
testId、seed、随机顺序和完整组索引，再把所选组报告封装为一个文件并原子写入 App 私有
outbox；只有该原子提交成功后才开始异步上传。取消或丢失未完成轮次时，内存中
的结果全部丢弃。完整批次重试时复用原来的 `reportId`，接收端按这些字段
幂等写入。

升级时，客户端会按 `testId` 检查旧版本遗留的单报告 outbox 文件：恰好包含
四组的完整轮次会转换成新批次；格式错误或缺组的旧集合会删除且不再发送。

### Reference QoE

QUIC 报告的顶层 `referenceQoe` 由 native player 与 reference
`xqc_log_qoe()` 共用的计算函数生成，不是 Kotlin 近似重算。主要字段包括：

- 汇总 `qoe`、`avgBitrateMbps`、`avgVmaf`、`switchPenalty`、
  `rebufferingTimeSec`、`ttffSec` 和 `wasteRate`；
- 10 个视频的 `qoeDetails` 和 `wasteDetails`；
- 每视频实际消费的 `bitratesMbps` 和 `videoConsumeTimeMs`；
- Reference 口径的接收/消费字节、视频接收时长、空闲时间和平均任务时间。

每个视频的 QoE：

```text
qoe_i = bitrate_sum_i / XQC_NORM_DURATION
        - max_bitrate_mbps * (rebuffer_i + ttff_i)
        - SMOOTH_PEN * switch_penalty_i
```

`switchPenalty` 单位为 Mbps。每视频值是已经消费的相邻分片码率变化绝对值之和：

```text
switch_penalty_i = Σ |bitrate[k] - bitrate[k - 1]|
```

第一个有效码率没有前驱，因此不产生切换惩罚。最终报告同时保存：

```text
referenceQoe.switchPenalty
referenceQoe.qoeDetails[i].switchPenalty
```

前者是 10 个视频的算术平均，后者是每视频明细。native 最终 Logcat 使用较短
字段名 `switch`。周期性 `qoeLog[]` 是运行时 telemetry，不重复保存最终
switch breakdown。

### TTFF 口径

第一个 feed item 是 warm-up：`video 0` 的 `ttffSec` 固定为 0。从
`video 1`（第二个视频）开始，进入视频到首个可见帧之间的实际等待计入 TTFF。
首视频的真实等待仍计入 rebuffer。报告通过以下字段声明该口径：

```json
"ttffPolicy": "video_0_zero_measure_videos_1_to_9"
```

汇总 `referenceQoe.ttffSec` 是包含首个 0 在内的 10 视频算术平均。汇总 QoE、
码率、VMAF、卡顿、切换惩罚和 TTFF 都按 10 个视频平均；总 waste 按总消费
字节与总接收字节加权。

历史 TCP fallback 报告没有 native XQUIC 算法证据，因此 schema v2 的
`referenceQoe` 为 `null`，并由 `transportMode` 明确标识。当前 Android 测试
流程只生成 QUIC 报告；接收器保留这条规则以安全兼容历史 schema v1/v2 数据。

### HTTP API

推荐通过同一个受 TLS 保护的控制面暴露：

```text
POST https://media.example.com/v1/xplayer/report
GET  https://media.example.com/v1/xplayer/report/healthz
GET  https://media.example.com/v1/xplayer/report/statistics
```

`GET .../statistics` 默认读取服务端保留的全部报告。若要筛选区间，需要同时传入
按服务端接收时间计算的毫秒边界：

```text
GET .../statistics?fromMs=1786564800000&toMs=1786651200000
```

区间语义为 `[fromMs, toMs)`，长度至少为完整 1 小时。响应按 Dashlet、DeLoad、
Gamora、Amphi 分组，并为每个运行级 Reference QoE 字段分别返回样本数和算术
平均值：QoE、码率、VMAF、Switch penalty、Rebuffer、TTFF、Waste、播放时长、
接收/消费/Idle/Task 时长和字节总量。历史 TCP fallback 报告只计入报告数，
不参与任何 Reference QoE 平均值。

媒体只走 UDP/443 上的 QUIC；报告上传使用 HTTPS/TCP，是独立的控制面请求，
不属于媒体 fallback。可在构建时覆盖报告地址：

```bash
./gradlew :app:assembleDebug \
  -PxplayerReportUrl=https://media.example.com/v1/xplayer/report
```

### 本地验证

```bash
python3 scripts/test_xplayer_report_server.py
```

### 部署接收器

接收器在 loopback 或受保护的后端端口运行，再由 TLS frontend 反向代理：

```bash
TARGET_HOST=media.example.net \
REMOTE_ROOT=/srv/xplayer-report \
REPORT_PORT=8444 \
REPORT_TIMEZONE=Asia/Shanghai \
  scripts/deploy_xplayer_report_server_to_aliyun.sh --dry-run

TARGET_HOST=media.example.net \
REMOTE_ROOT=/srv/xplayer-report \
REPORT_PORT=8444 \
REPORT_TIMEZONE=Asia/Shanghai \
  scripts/deploy_xplayer_report_server_to_aliyun.sh
```

服务状态和日志：

```bash
ssh media.example.net \
  'REPORT_ROOT=/srv/xplayer-report REPORT_TIMEZONE=Asia/Shanghai \
   /srv/xplayer-report/xplayer_report_service.sh status'

curl https://media.example.com/v1/xplayer/report/healthz

ssh media.example.net \
  'tail -F /srv/xplayer-report/logs/xplayer-report.log'
```

报告按服务端接收日期分目录保存：

```text
/srv/xplayer-report/data/YYYY-MM-DD/qoe-ratings.jsonl
```

日期来自接收器生成的 `receivedAtMs`，不信任客户端时间。跨午夜重试相同
`reportId` 仍只写一行。每行包含服务端接收时间、来源地址和完整报告。

### 安全与容量

- 生产环境必须使用受信 CA；客户端不得关闭证书校验；
- 后端 8444 不应直接暴露公网，只允许 TLS frontend 访问；
- 在公网部署前增加认证、来源访问控制、速率限制和存储配额；
- 不上传媒体 URL、认证 header、设备标识或 URI query；
- 为 receiver log 和 JSONL 数据设置监控、轮转和容量告警。
