# Tengine 部署

[中文](tengine-deployment.md) | [English](../en/tengine-deployment.md)

### 服务拓扑

推荐在同一标准端口提供两条明确分离的路径：

```text
Android XQUIC ── HTTP/3 / QUIC ── UDP/443 ── Tengine QUIC process
Browser/admin ───── HTTPS/TCP ─── TCP/443 ── Tengine TCP process
Report API ───────── HTTPS/TCP ─── TCP/443 ── local receiver:8444
```

UDP 和 TCP 使用独立的 Tengine master/worker。Android 测试流程的 feed 和媒体
只走 HTTP/3/QUIC；启动失败后为同一算法和 Seed 重建 QUIC 尝试，总计最多 5
次，绝不会进入 TCP 服务。`/v1/xplayer/report`、健康检查和聚合统计接口只
代理控制面，媒体路径不经过报告 receiver。

### 锁定源码

发布脚本锁定并校验：

| 组件 | 版本/commit |
| --- | --- |
| XQUIC | `aca19f9f56bf1340746236593da8828c767516a4` |
| Tengine | `fefc1e39c512c5fae3abff88e9c6041e4669e08f` |
| Tongsuo | `8.4.0` |

归档 SHA-256：

```text
Tengine  8fc008403fb4e6e036164b4b7565321eae21763c48da830765c350e73b6f659c
Tongsuo  57c2741750a699bfbdaa1bbe44a5733e9c8fc65d086c210151cfbc2bbd6fc975
```

构建边界：

1. coordinator 从精确 XQUIC commit 生成归档；
2. Linux build host 使用锁定 Tongsuo 构建 `libxquic.so`；
3. 只把经过 hash、symbol 和 focused test 验证的共享库返回 coordinator；
4. 目标服务器从官方锁定归档构建 Tengine/Tongsuo；
5. 部署 payload 包含 public XQUIC headers、Tengine module patch 和共享库，
   不包含 checkout、构建缓存或私钥。

### 构建 XQUIC shared library

```bash
SOURCE_HOST=builder.example.net \
REMOTE_BUILD_ROOT=/srv/xplayer-build/xquic \
ARTIFACT_DIR="$PWD/build/tengine-xquic" \
  scripts/build_xplayer_tengine_xquic_on_devbox.sh
```

脚本验证 commit、输入 fingerprint、动态符号、Tongsuo 版本和 focused policy
test。输出位于 `ARTIFACT_DIR`，不应手工替换未经验证的 `.so`。

### 构建并部署 Tengine

准备：

- Linux x86-64 目标服务器；
- build-essential、CMake 和基础开发工具；
- 可读的媒体 docroot；
- TLS certificate/private key；
- Android 媒体路径开放 UDP/443；如部署浏览器、管理或报告代理流量，再开放
  TCP/443；
- 仅对不可变 Tengine binary 授予 `CAP_NET_BIND_SERVICE`。

先 dry-run：

```bash
TARGET_HOST=media.example.net \
REMOTE_ROOT=/srv/xplayer-tengine \
MEDIA_ROOT=/srv/xplayer-media/current/docroot \
MEDIA_4K_ROOT=/srv/xplayer-4k-media/current \
CERTIFICATE=/etc/xplayer/tls/server.crt \
PRIVATE_KEY=/etc/xplayer/tls/server.key \
APP_CA_CERT=/absolute/local/path/server.crt \
EXPECTED_SERVER_IP=203.0.113.10 \
CANARY_PORT=443 \
  scripts/deploy_xplayer_tengine_to_aliyun.sh --dry-run
```

确认计划后执行部署：

```bash
TARGET_HOST=media.example.net \
REMOTE_ROOT=/srv/xplayer-tengine \
MEDIA_ROOT=/srv/xplayer-media/current/docroot \
MEDIA_4K_ROOT=/srv/xplayer-4k-media/current \
CERTIFICATE=/etc/xplayer/tls/server.crt \
PRIVATE_KEY=/etc/xplayer/tls/server.key \
APP_CA_CERT=/absolute/local/path/server.crt \
EXPECTED_SERVER_IP=203.0.113.10 \
CANARY_PORT=443 \
SCHEDULER=minrtt \
  scripts/deploy_xplayer_tengine_to_aliyun.sh
```

部署采用不可变 release 和原子 `current` symlink：

```text
<REMOTE_ROOT>/releases/<immutable-id>/
<REMOTE_ROOT>/current -> releases/<immutable-id>
```

证书和私钥通过绝对路径引用，不复制进 release。

### 调度与传输参数

`xquic_xplayer_profile on` 配置与实验 player 对齐的 CUBIC、多路径、ACK
scheduling、scheduler extension、deadline reinjection mode 2、standby probing、
1200-byte packets 和相关 ACK 参数。module 读取每个请求上的
`x-amphi-video-index` 与 `x-chorus-expected-time-us`。

默认 scheduler：

```bash
SCHEDULER=minrtt scripts/deploy_xplayer_tengine_to_aliyun.sh
```

Chorus 实验：

```bash
SCHEDULER=chorus scripts/deploy_xplayer_tengine_to_aliyun.sh
```

Amphi 多流与 threshold/deadline reinjection 的生效不能只依据配置文件。真机
验收应同时检查客户端 `path_first_send/path_first_recv`、服务端 request header、
多 stream trace、scheduler decision 和 reinjection counter。

### 运行状态

```bash
TARGET_HOST=media.example.net \
REMOTE_ROOT=/srv/xplayer-tengine \
  scripts/verify_xplayer_tengine_canary.sh

ssh media.example.net \
  '/srv/xplayer-tengine/xplayer_tengine_service.sh status'

ssh media.example.net \
  '/srv/xplayer-tengine/xplayer_tengine_service.sh restart'
```

健康状态要求：

- QUIC 和 TCP PID 文件都对应正确的 master；
- 每个 master 有一个 worker；
- UDP/443 与 TCP/443 都在监听；
- 动态 XQUIC symbols 与 release manifest 一致；
- feed、MPD 和显式 Range 请求返回预期状态和长度。

### 日志上限

服务管理器对日志分别限额和轮转：

| 日志 | 单文件上限 | 保留数量 |
| --- | ---: | ---: |
| `xquic.log` | 24 MiB | 5 |
| `access-quic.log` | 8 MiB | 3 |
| `access-tcp.log` | 16 MiB | 3 |
| 每个 error log | 8 MiB | 3 |

verifier 还检查日志总量不超过 384 MiB。生产环境应另外配置磁盘监控和告警。

```bash
ssh media.example.net \
  'tail -F /srv/xplayer-tengine/logs/error-quic.log \
           /srv/xplayer-tengine/logs/error-tcp.log \
           /srv/xplayer-tengine/logs/xquic.log'
```

### 端点与 TLS

推荐端点：

```text
https://media.example.com/v1/xplayer/feed
https://media.example.com/resource/videos/...
https://media.example.com/v1/xplayer/feed-4k
https://media.example.com/resource-4k/videos/...
https://media.example.com/v1/xplayer/report
https://media.example.com/v1/xplayer/report/statistics
```

实验 IP endpoint 必须使用包含对应 IP SAN 的证书。生产环境应使用 DNS 名、
受信 CA 和完整证书校验。不要在面向公网的客户端中禁用 TLS 验证，也不要将
private key 放入构建产物或 release。
