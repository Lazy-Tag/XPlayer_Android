# Android Native Player

English | [中文](../zh-CN/android-native-player.md)

### Architecture

XPlayer keeps networking, ABR, preloading, allocation, switch models, and
Reference QoE calculation in the C core. Android owns experiment orchestration,
system network handles, Media3 decoding, and user interaction.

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

Media3 never opens a remote MPD or media URL and never performs independent
ABR. Native XQUIC downloads every media byte and publishes it through the
incremental SegmentStore. Each response-body callback makes newly received
bytes readable immediately; readers do not wait for a complete fragment or
FIN.

Video and audio use separate H3 Range requests. A fixed AAC representation is
requested only after the corresponding video decision has successfully
started. Native maps the selected video SIDX interval to all overlapping audio
SIDX references, so AAC boundary drift remains synchronized. Audio bypasses
the video request queue, in-flight counter, bandwidth estimator, algorithms,
QoE, waste, and cache telemetry. ABR keeps six stable actions. The standard
server feed uses the exact BBB training ladder for every video; the 4K server
feed uses one separate fixed six-rung UHD ladder for every video. Media3
selects the single audio representation as a fixed track and
requests audio focus for audible playback.

### Playback modes

- **Seeded Simulation** uses the reference timing, deterministic seed, and
  empirical switch distribution in the native consumer. The on-screen
  renderer mirrors native video and position state without submitting a
  second playback clock to the algorithms.
- **Interactive Renderer** uses Media3 and real user actions to drive position,
  first-frame, buffering, seek, and navigation events. Native code continues
  to own downloading, representation selection, and QoE state.

Both modes share the playlist, SegmentStore, and decoder path. Seeded mode
retains 15 model states, plays the first ten entries, and maps those entries to
ten distinct physical MPDs from the playlist.

### Android adaptation boundary

`xquic/src/main/cpp/xplayer/upstream/` is the player snapshot pinned by
`UPSTREAM_COMMIT`. The Android adaptation follows these constraints:

- only public XQUIC HTTP/3 accessors are used;
- algorithm clocks are monotonic, while packet-ingress timestamps use the
  realtime clock domain expected by XQUIC;
- required event APIs are provided by the local libev compatibility adapter;
- the player uses `xplayer_config.h` to avoid a collision with libev's
  `config.h`;
- the consumer is stoppable and joinable and never terminates the Android
  process with `exit()`;
- MPD parsing uses the pinned Android libxml2 build;
- Java `jlong`, C `uint64_t`, and NDK `net_handle_t` preserve the full 64-bit
  Android `NetworkHandle` value.

Command-line and upstream test entry points remain available for provenance
but are not linked into the APK. Upstream licenses are retained next to the
snapshot.

### Concurrency and lifecycle

Each session has one owner event loop. Network updates, playback events,
cancellation, and QoE changes are serialized onto that loop. Stop and destroy
follow this order:

1. reject new events and request native stop;
2. wake decision and SegmentStore waiters;
3. stop and join workers and the consumer;
4. destroy the XQUIC engine and requests;
5. release player, MPD, video, and JNI-owned objects.

Playback visits use monotonically increasing epochs. Late renderer events and
readers from an older epoch cannot update the new page, and cancelled or failed
partial bodies are never reused across epochs.

### Network and transport

The client fetches the feed through native HTTP/3 before creating the media
session. One native session uses one authority and one H3 connection. All MPD,
initialization, and media Range requests must share the same scheme, host, and
effective port.

Wi-Fi and cellular `NetworkHandle` values map to separate XQUIC paths. Confirm
real multipath operation with `socket_network_bind`, `path_create_applied`,
`path_first_send`, and `path_first_recv` events; a system network icon or a
successful handshake alone is not sufficient evidence.

### Logs and verification

```bash
ANDROID_SERIAL=<serial> ./scripts/capture_xplayer_logs.sh
bash scripts/test_xplayer_host.sh
./gradlew :app:testDebugUnitTest :app:assembleDebug
```

Primary Logcat tags:

- `XPlayerUI` for tests, Activity lifecycle, and interaction;
- `XPlayerNetwork` for Android network callbacks, interfaces, and 64-bit handles;
- `XPlayerMedia3` for preparation, state, first frame, dropped frames, and decoder errors;
- `XPlayerBridge` / `XPlayerJNI` for sessions, epochs, callbacks, and SegmentStore;
- `XPlayerNative` for provider, request, socket, path, and algorithm diagnostics.

Header values, tokens, URI user information/query strings, and media payloads
are redacted.
