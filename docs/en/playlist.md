# Playlist and Media Format

English | [中文](../zh-CN/playlist.md)

### Content and licensing

The published 4K playlist contains 30-second experimental clips from ten
Blender Open Movies:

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

Source UUIDs, official URLs, original sizes, SHA-256 values, clip offsets,
licenses, and attribution are recorded in:

```text
scripts/catalog/xplayer_playlist_4k.json
```

The dedicated 4K catalog is a build input and is not packaged in the APK. The
deployed fixed-BBB standard catalog is recorded at
`scripts/catalog/xplayer_playlist.json` and is not overwritten or deleted by
the 4K build/deployment path. The 4K catalog pins ten different complete
Blender Open Movies mirrored by Wikimedia Commons under the
CC BY terms recorded by the catalog. Generated releases include an
`ATTRIBUTION.md` file with item-level attribution, source raster, and whether
the generated 4K rendition is native or upscaled.

### Fixed server ladders

The two published feeds each use one fixed six-action ladder. A representation
index therefore has the same bandwidth meaning for every video in that feed.

Standard feed (`bbb-fixed-6-v1`, using the 1080p source pool):

| Action | Raster | Bandwidth |
| ---: | ---: | ---: |
| 0 | 320x180 | 300 kbps |
| 1 | 640x360 | 750 kbps |
| 2 | 768x432 | 1,200 kbps |
| 3 | 1024x576 | 1,850 kbps |
| 4 | 1280x720 | 2,850 kbps |
| 5 | 1280x720 | 4,300 kbps |

This is the exact Big Buck Bunny/reference action space. “1080p source” names
the source collection; the experiment encodes that collection to the exact BBB
ladder so the Reference and trained Gamora action indices remain comparable.

4K feed (`uhd-fixed-6-v1`):

| Action | Raster | Bandwidth |
| ---: | ---: | ---: |
| 0 | 640x360 | 700 kbps |
| 1 | 854x480 | 1,200 kbps |
| 2 | 1280x720 | 3,000 kbps |
| 3 | 1920x1080 | 5,500 kbps |
| 4 | 2560x1440 | 9,000 kbps |
| 5 | 3840x2160 | 14,000 kbps |

Every video also follows the same container and timeline contract:

- exactly six H.264 Main representations at 25 fps in the selected feed;
- strictly increasing bandwidths; equal raster sizes are allowed for distinct
  quality actions (the last two BBB actions are both 720p);
- one fixed AAC-LC representation at 128 kbps, 48 kHz, stereo; audio never
  participates in ABR;
- 30 seconds split into fifteen exact two-second random-access fragments;
- one fragmented MP4 per selected video representation with
  `ftyp + moov + sidx + (moof + mdat) × 15 + mfra` ordering;
- one separate audio fragmented MP4. AAC access-unit boundaries may drift by
  up to one 1024-sample frame from two seconds, so A/V alignment uses the real
  SIDX presentation intervals rather than assuming equal reference indices;
- DASH on-demand `SegmentBase` with adjacent `Initialization` and `indexRange`;
- an identical chunk timeline and an identical ladder within each feed.

The algorithms keep a stable six-action decision space so the trained Gamora
model and the Reference baselines retain their dimensions. The runtime still
contains the following compatibility mapping for third-party variable-ladder
feeds, but neither published server feed uses it:

| Local representations | Actions 0, 1, 2, 3, 4, 5 map to |
| --- | --- |
| 1 | 0, 0, 0, 0, 0, 0 |
| 2 | 0, 0, 0, 1, 1, 1 |
| 3 | 0, 0, 1, 1, 2, 2 |
| 4 | 0, 1, 1, 2, 2, 3 |
| 5 | 0, 1, 2, 2, 3, 4 |
| 6 | 0, 1, 2, 3, 4, 5 |

Request byte sizes, playback bitrate, VMAF, switch penalty, and per-video
rebuffer penalty use the selected representation. Audio remains outside this
mapping and outside all ABR decisions.

Before encoding, the builder verifies each official source's size and SHA-256.
After encoding, it parses MP4/SIDX again, validates duration, size, and SAP for
every reference, and checks codec, profile, level, resolution, and frame rate
with ffprobe. MPD byte ranges are generated from final-file offsets.

The 30-second boundary matches the Interactive switch model. The global
distribution has effective support to approximately 29.754 seconds, so the
last fragment starts at 28 seconds; an extra fragment starting at 30 seconds
would have zero reach probability.

### Generate media

The 4K encoder requires Python 3, curl, ffmpeg/ffprobe, and libx264:

```bash
python3 scripts/build_xplayer_video_playlist.py \
  --catalog scripts/catalog/xplayer_playlist_4k.json \
  --source-cache /path/to/xplayer-source-cache \
  --output /path/to/xplayer-playlist \
  --jobs 2 --threads 6

# Verify an existing output only
python3 scripts/build_xplayer_video_playlist.py \
  --catalog scripts/catalog/xplayer_playlist_4k.json \
  --source-cache /path/to/xplayer-source-cache \
  --output /path/to/xplayer-playlist \
  --verify-only
```

Use `--jobs` and `--threads` to cap local concurrency. The content-addressed
download cache can be reused across builds. `--force` regenerates encoded
output but never skips source-hash, source-raster, duration, or audio
validation.

The standard feed reuses the reference `fixed-bbb` video units on Devbox and
adds the matching AAC unit from each 1080p source without re-encoding video:

```bash
scripts/package_xplayer_fixed_bbb_on_devbox.sh
```

### Publish media

The standard feed remains under `/resource/`; the 4K bundle remains under its
independent `/resource-4k/` root:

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

The two feeds are isolated:

```text
Standard: https://media.invalid/v1/xplayer/feed    -> /resource/
4K:       https://media.invalid/v1/xplayer/feed-4k -> /resource-4k/

/srv/xplayer-4k-media/current/
├── playlist.json
├── ATTRIBUTION.md
└── videos/<video-id>/
    ├── manifest.mpd
    ├── <six fixed video-representation IDs>.mp4
    └── a0_128k.mp4
```

On the App home screen, leave **Use 4K video source** unchecked for the
standard feed. Enabling it switches the configured endpoint to `feed-4k` and
adds a client-side requirement that all ten videos advertise a 4K rendition.

### Feed schema and client sequence

The client stores one feed endpoint. The home screen accepts a server
`IP/domain:port` and a playlist path and combines them into one HTTPS URL:

```text
media.example.com:443
/v1/xplayer/feed

=> https://media.example.com:443/v1/xplayer/feed
```

Client sequence:

1. native XQUIC fetches the feed over HTTP/3/QUIC;
2. a connection failure tears down the current feed/native session and creates
   a fresh QUIC attempt for the same algorithm and seed. Native metadata ready
   confirms startup; after five total failed attempts the campaign exits. The
   Android test player never retries the feed or media over TCP;
3. the client validates the schema, format ID, same-origin `mediaBasePath`, ten
   safe relative MPD paths, the selected feed's six representations, the fixed
   AAC representation, and fifteen video chunks;
4. ten distinct MPDs are submitted to the native provider together;
5. MPD, init/index Range, and media Range requests share one H3 connection;
   after a video chunk has been selected and requested, native sends a separate
   companion audio Range covering the same presentation interval;
6. Media3 reads only the native SegmentStore and never accesses the network.

Audio is deliberately outside the experiment decision path: it is absent from
the preload/request queue, video in-flight limit, bandwidth estimator,
SMDP/Amphi input, representation decisions, QoE, waste, and video cache
telemetry. It still consumes real network capacity because it is a real H3
stream. If a pinned official source is absent from the build cache, the builder
downloads it from the catalog URL, verifies its size and SHA-256, and generates
the audio file before deployment; the Android app never fetches third-party
sources at runtime.

The feed and its `mediaBasePath` must share the same scheme, host, and effective
port. One native session creates one H3 connection, so every MPD must use the
same authority. Playlist data remains in memory only for the active test.
