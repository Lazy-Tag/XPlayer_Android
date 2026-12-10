# XPlayer Documentation

English | [中文](../zh-CN/README.md)

This documentation set covers builds, experiment reproduction, service
deployment, and operations. All commands use placeholder hosts, domains, and
directories. Set the environment variables documented by each script for the
target environment.

| Document | Scope |
| --- | --- |
| [App user guide](app-user-guide.md) | Home-screen settings, multi-round tests, playback controls, ratings, upload, and troubleshooting |
| [Android native player](android-native-player.md) | Native algorithm core, JNI, SegmentStore, Media3, and lifecycle |
| [Playlist and media format](playlist.md) | Isolated standard/4K feeds, ten videos, one fixed six-rung ladder per feed plus fixed AAC, DASH/fMP4 constraints, generation, and deployment |
| [Gamora Android model](gamora-android.md) | Checkpoint export, native inference format, and golden verification |
| [QoE and reports](reporting.md) | Four-group tests, ratings, Reference QoE schema, upload, and daily storage |
| [Tengine deployment](tengine-deployment.md) | QUIC media on UDP/443, TCP control services, log rotation, and health checks |
| [Native dependencies](native-dependencies.md) | Locked versions, three-ABI builds, symbols, and 16 KiB alignment checks |

See the [root README](../../README.md) for the project overview and quick build.
