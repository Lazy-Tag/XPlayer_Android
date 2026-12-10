# XPlayer

English | [中文](docs/zh-CN/README.md)

XPlayer is an Android player for mobile multipath short-video experiments.
The feed, DASH manifests, initialization ranges, and media fragments are
fetched through native XQUIC over HTTP/3 and QUIC. Media3 is used only for
DASH/fMP4 extraction, decoding, and rendering; it does not create a second
media-download path.

## Features

- Ten real short videos with a uniform six-representation bitrate ladder and
  two-second DASH fragments;
- Configurable multi-round campaigns: choose any non-empty subset of Dashlet,
  DeLoad, Gamora, and Amphi; each round generates a fresh seed and runs every
  selected algorithm once in a blinded random order;
- Real on-screen decoding in both Seeded Simulation and Interactive Renderer;
- Independent binding of Android Wi-Fi and cellular networks to XQUIC paths;
- QUIC-only feed and media delivery on UDP/443, with a fresh QUIC session
  retried up to five total attempts for the same algorithm and seed;
- Reference-compatible QoE details plus an optional 1–10 subjective score;
- Test progress, active transport, and aggregate XPlayer bandwidth estimates.

## Build and test

Build with JDK 17, SDK Platform 34, Android Build Tools 35.0.0, NDK 27.2.12479018, and SDK CMake 3.31.6.
The repository contains controlled native artifacts for all three supported
ABIs, so a normal Gradle build does not download or rebuild XQUIC.

```bash
./gradlew :app:testDebugUnitTest :app:assembleDebug
bash scripts/test_xplayer_host.sh
python3 scripts/test_xplayer_report_server.py
```

The debug APK is written to:

```text
app/build/outputs/apk/debug/app-debug.apk
```

Set your deployment endpoints in the project’s ignored `local.properties` file or with Gradle properties. Gradle properties take precedence. The default host is reserved and does not provide an experiment service.

```bash
./gradlew :app:assembleDebug \
  -PxplayerFeedEndpoint=https://media.example.com/v1/xplayer/feed \
  -Pxplayer4kFeedEndpoint=https://media.example.com/v1/xplayer/feed-4k \
  -PxplayerReportUrl=https://media.example.com/v1/xplayer/report
```

Optional Gradle properties `xplayerTenantId` and `xplayerClientId` supply media request headers for deployments that require them.

Report uploads use system trust by default. For a private CA, set `-PxplayerDeploymentRes` to an external Android resource directory containing a domain-scoped `xml/network_security_config.xml` and its public certificate under `raw/`. Supply deployment properties with `-P` or in your user Gradle properties.

The media service must accept UDP/443. The Android test player never falls back
to TCP for feed or media; TCP/443 may still be used independently by browser,
administrative, and report-upload traffic. The APK stores only the feed
endpoint, not a list of per-video MPD URLs. A validated feed is fetched for
each group attempt and retained in memory only for that run.

## Diagnostics

Capture redacted cross-layer logs from a connected Android device with:

```bash
ANDROID_SERIAL=<serial> ./scripts/capture_xplayer_logs.sh
```

The primary Logcat tags are `XPlayerUI`, `XPlayerNetwork`, `XPlayerMedia3`,
`XPlayerBridge`, `XPlayerJNI`, and `XPlayerNative`. Authentication headers,
URI query parameters, and media payloads are intentionally excluded.

## Documentation

- [Documentation index](docs/en/README.md)
- [App user guide](docs/en/app-user-guide.md) · [中文版](docs/zh-CN/app-user-guide.md)
- [Android native player](docs/en/android-native-player.md)
- [Playlist and media format](docs/en/playlist.md)
- [Gamora Android model](docs/en/gamora-android.md)
- [QoE, ratings, and report upload](docs/en/reporting.md)
- [Tengine deployment and operations](docs/en/tengine-deployment.md)
- [Native dependencies](docs/en/native-dependencies.md)

## Upstream projects

XPlayer builds on the Android QUIC SDK from
[TekiXquic](https://github.com/yangqingyuan/TekiXquic) and uses
[Alibaba XQUIC](https://github.com/alibaba/xquic). Third-party notices and
licenses are preserved with their corresponding source and license files.
