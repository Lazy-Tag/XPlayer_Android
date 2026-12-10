# Playlist 与媒体格式

[中文](playlist.md) | [English](../en/playlist.md)

### 内容与许可

发布的 4K playlist 包含 10 个 Blender Open Movies 的 30 秒实验片段：

1. The Daily Dweebs
2. Glass Half
3. Big Buck Bunny
4. Sintel
5. Tears of Steel
6. Charge
7. SINGULARITY
8. Spring
9. Coffee Run
10. Cosmos Laundromat: First Cycle

源 UUID、官方 URL、原始文件大小、SHA-256、截取起点、许可和署名记录在：

```text
scripts/catalog/xplayer_playlist_4k.json
```

4K catalog 只用于构建，不进入 APK。线上固定 BBB 标准 catalog 保存在
`scripts/catalog/xplayer_playlist.json`，4K 构建和部署不会覆盖或删除它。
4K catalog 固定了 Wikimedia Commons 镜像的 10 部不同完整 Blender Open
Movies，并按 catalog 标记的 CC BY 条款发布。生成目录中
的 `ATTRIBUTION.md` 保存逐条署名、源分辨率，以及生成的 4K 档是原生还是上采样。

### 服务端固定码率梯度

两个线上 Feed 分别使用一套固定的六档 action。同一 Feed 内，representation
序号在 10 个视频中的 bandwidth 含义完全一致。

标准 Feed（`bbb-fixed-6-v1`，使用 1080p 素材池）：

| Action | 分辨率 | Bandwidth |
| ---: | ---: | ---: |
| 0 | 320x180 | 300 kbps |
| 1 | 640x360 | 750 kbps |
| 2 | 768x432 | 1,200 kbps |
| 3 | 1024x576 | 1,850 kbps |
| 4 | 1280x720 | 2,850 kbps |
| 5 | 1280x720 | 4,300 kbps |

这就是 BBB/reference 的精确动作空间。“1080p 素材”描述的是源素材集合；实验
编码仍严格使用 BBB 梯度，从而让 reference baseline 和 Gamora 训练模型的
action 序号保持可比。

4K Feed（`uhd-fixed-6-v1`）：

| Action | 分辨率 | Bandwidth |
| ---: | ---: | ---: |
| 0 | 640x360 | 700 kbps |
| 1 | 854x480 | 1,200 kbps |
| 2 | 1280x720 | 3,000 kbps |
| 3 | 1920x1080 | 5,500 kbps |
| 4 | 2560x1440 | 9,000 kbps |
| 5 | 3840x2160 | 14,000 kbps |

每个视频还遵守同一套容器和时间轴约束：

- 当前 Feed 固定为 6 档 H.264 Main 视频表示，25 fps；
- bandwidth 严格递增；不同质量 action 可以共享同一分辨率（BBB 最后两档
  都是 720p）；
- 1 档固定 AAC-LC 音频表示：128 kbps、48 kHz、双声道；音频不参与 ABR；
- 30 秒，15 个严格 2 秒的 random-access fragment；
- 每档视频一个 fragmented MP4；box 顺序为
  `ftyp + moov + sidx + (moof + mdat) × 15 + mfra`；
- 音频使用独立 fragmented MP4。AAC access unit 边界可能相对 2 秒边界漂移
  最多一个 1024-sample frame，因此 A/V 对齐读取真实 SIDX 时间区间，而不是
  假定音频、视频 reference index 相同；
- DASH on-demand `SegmentBase`；`Initialization` 与 `indexRange` 相邻；
- 同一 Feed 内所有 representation 与视频拥有相同 chunk 时间轴和固定梯度。

算法内部保留固定 6 个 ABR action，使 Gamora 训练模型和 reference baseline
的输入维度不变。运行时仍保留下表以兼容第三方的可变梯度 Feed，但当前两个
线上 Feed 都不会使用该映射：

| 当前视频档数 | action 0、1、2、3、4、5 映射为 |
| --- | --- |
| 1 | 0、0、0、0、0、0 |
| 2 | 0、0、0、1、1、1 |
| 3 | 0、0、1、1、2、2 |
| 4 | 0、1、1、2、2、3 |
| 5 | 0、1、2、2、3、4 |
| 6 | 0、1、2、3、4、5 |

请求字节数、实际播放码率、VMAF、switch penalty 和单视频 rebuffer penalty
均按选中的真实 representation 计算。音频不参与该映射，也不参与 ABR 决策。

生成器在编码前校验官方源文件大小和 SHA-256，编码后重新解析 MP4/SIDX，
核对每个 reference 的时长、大小和 SAP，并通过 ffprobe 检查 codec、profile、
level、分辨率和帧率。MPD 中的 byte range 来自最终文件的实际 offset。

30 秒边界与 Interactive 滑动模型一致：全局分布的有效支持约为 29.754 秒，
最后一个分片从 28 秒开始，因此不需要一个从 30 秒开始且到达概率为零的额外
分片。

### 生成媒体

4K 编码器需要 Python 3、curl、ffmpeg/ffprobe 和 libx264：

```bash
python3 scripts/build_xplayer_video_playlist.py \
  --catalog scripts/catalog/xplayer_playlist_4k.json \
  --source-cache /path/to/xplayer-source-cache \
  --output /path/to/xplayer-playlist \
  --jobs 2 --threads 6

# 只验证已有输出
python3 scripts/build_xplayer_video_playlist.py \
  --catalog scripts/catalog/xplayer_playlist_4k.json \
  --source-cache /path/to/xplayer-source-cache \
  --output /path/to/xplayer-playlist \
  --verify-only
```

用 `--jobs` 和 `--threads` 限制本机并行度。按内容哈希命名的下载缓存可以跨构建
复用；`--force` 会重新编码输出，但不会跳过源哈希、分辨率、时长和音轨验证。

标准 Feed 直接复用 Devbox 中 reference 的 `fixed-bbb` 视频文件，并从对应
1080p 单元复制 AAC，不重新编码视频：

```bash
scripts/package_xplayer_fixed_bbb_on_devbox.sh
```

### 发布媒体

标准源继续位于 `/resource/`，4K bundle 位于独立的 `/resource-4k/`：

```bash
LOCAL_PLAYLIST_DIR=/path/to/xplayer-playlist \
  scripts/deploy_xplayer_media_to_aliyun.sh --dry-run

LOCAL_PLAYLIST_DIR=/path/to/xplayer-playlist \
  scripts/deploy_xplayer_media_to_aliyun.sh

REUSE_PINNED_TENGINE=1 scripts/deploy_xplayer_tengine_to_aliyun.sh
scripts/verify_xplayer_tengine_canary.sh

SOURCE_PLAYLIST_DIR=/srv/src/xquic-mptack/exp/xplayer_playlist_fixed_bbb \
  scripts/deploy_xplayer_server_to_aliyun.sh --dry-run

SOURCE_PLAYLIST_DIR=/srv/src/xquic-mptack/exp/xplayer_playlist_fixed_bbb \
  scripts/deploy_xplayer_server_to_aliyun.sh
```

两个 feed 彼此隔离：

```text
标准： https://media.invalid/v1/xplayer/feed    -> /resource/
4K：   https://media.invalid/v1/xplayer/feed-4k -> /resource-4k/

/srv/xplayer-4k-media/current/
├── playlist.json
├── ATTRIBUTION.md
└── videos/<video-id>/
    ├── manifest.mpd
    ├── <该视频固定的六个 representation ID>.mp4
    └── a0_128k.mp4
```

App 首页不勾选“使用 4K 视频源”时继续使用标准 feed；勾选后切换到
`feed-4k`，并在启动 native 之前额外校验 10 个视频是否都声明了 4K 档。

### Feed schema 与客户端顺序

客户端只保存一个 feed endpoint。首页可以分别配置服务器 `IP/域名:端口` 和
playlist path；两项会组合成一个 HTTPS URL，例如：

```text
media.example.com:443
/v1/xplayer/feed

=> https://media.example.com:443/v1/xplayer/feed
```

客户端顺序：

1. native XQUIC 通过 HTTP/3/QUIC GET feed；
2. 连接失败后销毁当前 feed/native session，使用同一算法和 Seed 新建 QUIC
   尝试；收到 native metadata ready 才确认启动成功。总计 5 次仍失败则退出
   campaign，Android 测试播放器不会再通过 TCP 请求 feed 或媒体；
3. 校验 schema、format ID、同源 `mediaBasePath`、10 个安全相对 MPD 路径、
   所选 Feed 固定的 6 档 representation、固定 AAC representation 和 15 个
   视频 chunk；
4. 将 10 个不同 MPD 一次性交给 native provider；
5. 在同一 H3 connection 上读取 MPD、init/index Range 和 media Range；视频
   分片完成选择并成功发起后，native 再发一条覆盖同一时间区间的音频 Range；
6. Media3 只读取 native SegmentStore，不直接联网。

音频严格位于实验决策链之外：不会进入 preload/request queue、视频 inflight
上限、带宽估计、SMDP/Amphi 输入、码率决策、QoE、waste 或视频缓存 telemetry。
它仍是实际 H3 stream，因此会占用真实链路容量。若构建缓存中没有对应官方源，
生成器会按 catalog URL 下载，校验文件大小与 SHA-256，再生成音频并部署；Android
运行时不会直接访问第三方源站。

feed 与其下发的 `mediaBasePath` 必须共享 scheme、host 和 effective port。
一次 native session 只建立一条 H3 connection，因此所有 MPD 也必须使用同一
authority。playlist 数据只保留在本轮内存中。
