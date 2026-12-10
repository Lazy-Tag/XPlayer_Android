# XPlayer App User Guide

English | [中文](../zh-CN/app-user-guide.md)

This guide describes the participant-facing Android app. Deployment, media
format, native implementation, and report-server operations are documented
separately in the other XPlayer guides.

## Before you start

- Install the current XPlayer APK on Android 6.0 (API 23) or later.
- Make sure the configured media server is reachable over UDP/443. The test
  player does not fall back to TCP for the feed or media.
- For multipath experiments, enable both Wi-Fi and cellular data before
  starting. XPlayer reports path binding in Logcat; the Android network icons
  alone do not prove that both paths carried traffic.
- Keep the app in the foreground during a test campaign. Use **Stop and
  initialize** before changing networks or experiment settings.

## Home-screen configuration

### Playback mode

- **Seed simulation** reproduces the native reference timing and sampled swipe
  behavior. Video is decoded on screen, but the renderer only mirrors the
  native simulation and does not control the algorithm clock.
- **Interactive video** lets the participant swipe vertically, tap to
  pause/resume, seek, and hold for 2× playback. Real renderer events drive the
  native player state.

The selected playback mode is fixed for the complete campaign.

### Playlist service

The app stores only one feed endpoint, not a local list of MPD URLs.

- **IP/domain:port** is the HTTPS authority, for example
  `media.example.com:443`.
- **Playlist path** is the feed API path, normally `/v1/xplayer/feed`.
- **Use 4K video source** switches both fields to the isolated
  `https://media.invalid/v1/xplayer/feed-4k` endpoint. Leave it disabled to
  keep using the existing standard feed. In 4K mode the App also rejects any
  feed whose ten videos do not all advertise a 4K rendition.

At the beginning of every algorithm group, XPlayer fetches a fresh playlist
through native HTTP/3. The feed and every MPD/media URL returned by it must
use the same authority accepted by the native session.

### Subjective rating

**Subjective rating (1–10)** is disabled by default, so objective QoE is
uploaded without showing a dialog. Enable it to require a score after each
algorithm group.

### Number of test rounds

Enter **Test rounds** from 1 through 100. One round means:

1. XPlayer generates a new non-negative seed;
2. that same seed is used for every algorithm selected on the home page;
3. the selected algorithms run exactly once in a randomized, blinded order;
4. after all selected groups finish, the next round receives another seed.

Seeds are unique within one running campaign. **Current Seed** is shown for
diagnostics and reproducibility; it is not manually entered.

## Running a campaign

1. Select the playback mode.
2. Verify the playlist authority and path.
3. Enable **Use 4K video source** only when the isolated 4K feed is desired.
4. Select at least one algorithm group; leave only Amphi selected for an
   Amphi-only run.
5. Enable or disable subjective rating.
6. Enter the desired number of test rounds.
7. Tap **Start test**.

The progress line distinguishes rounds from algorithm groups:

```text
Test progress: round 2 / 5 · current round 3 / 4 groups
```

Algorithm names and their randomized order are intentionally hidden from the
participant UI. Each group gets a new playback session and report `runId`.
The selected groups in one round share a round `testId` and seed. A campaign ID and
round suffix keep reports from different seeds traceable.

When a group completes:

- with rating enabled, select one score from 1 to 10 and tap **Submit**;
- with rating disabled, objective QoE is captured into the current round immediately;
- results before the final selected group stay only in the active round's memory buffer;
- the final selected group atomically publishes the complete report set to the
  local outbox, and only then can network upload begin;
- XPlayer initializes the next randomized algorithm automatically.

After the final selected group, XPlayer automatically starts the next configured round. It
stops only after every round has completed, or when the user presses **Stop and
initialize**. Stopping, resetting, failing, or destroying the activity
before the selected groups finish discards every buffered report from that incomplete round. The
**Manual upload** button cannot upload those incomplete in-memory results.

## Playback and status controls

- **QUIC · UDP/443** means the active media path is native HTTP/3/QUIC.
- A group starts with a fresh QUIC feed request and native QUIC session. If it
  cannot reach native metadata readiness within 15 seconds, the app tears down
  that attempt and retries the same algorithm and seed. Five failed attempts
  cancel the complete campaign and discard the incomplete round; TCP media
  fallback is never started. Every failure prints its `N/5` attempt count on
  the test page and in the diagnostic log.
- **Total bandwidth** is the aggregate bandwidth estimate produced by the
  native XPlayer core; it is not the Android system link speed.
- **Video / Stats** switches between an unobstructed video view and the compact
  playback/QoE overlay.
- **Stop and initialize** cancels the current group and all remaining
  groups/rounds, closes any pending retry, network monitor, renderer, and
  native session, and returns to a startable home screen. It retains a valid
  test-round count but generates a new seed on the next start.
- **Manual upload** asks the report uploader to retry every pending outbox
  record. It does not interrupt playback.
- **Remote QoE / Waste statistics** reads aggregate results from the report
  server. The default range is all retained reports. Presets cover the most
  recent 1, 6, 24, 72, or 168 hours; a custom interval uses two integer
  “hours ago” boundaries and must span at least one hour.

The statistics dialog prints one compact section for each algorithm. It
highlights mean Reference QoE and waste rate, followed only by the QoE terms
needed for comparison: bitrate, rebuffering, TTFF, and switch penalty. A single
valid-sample/report count appears in the algorithm heading. The receiver keeps
the full aggregate schema for offline analysis, but the participant screen
does not show VMAF, byte counters, or internal timing details. Legacy TCP
fallback reports remain visible in historical report counts but are never used
as native QUIC algorithm samples; the current test runner no longer creates
them.

With **Stats** enabled during a test, a dedicated panel below the decoded video
renders a compact three-video cache window without covering the video: the
current video and the next two videos. Each chunk keeps its native
download/cache state and representation color. The same panel shows the
current video's TTFF, the cumulative TTFF for the run,
and the final-report TTFF mean; while the first frame is still pending it is
labelled explicitly.

## Reports and rating behavior

Every completed group produces an objective QoE report in memory. A rating is
optional at campaign configuration time but, when enabled, no default score is
chosen: the participant must tap a 1–10 row before **Submit** becomes available.
Reports become upload-eligible only as one complete selected-group round. Partial
rounds are deliberately discarded rather than persisted or uploaded.

Report upload uses HTTPS/TCP and is independent of the QUIC-only media
transport. A TCP report upload therefore does not constitute media fallback.
Failed uploads remain in the app-private outbox and are retried on app launch
or when **Manual upload** is tapped.

## Troubleshooting

### Start is rejected

- Test rounds must be an integer from 1 to 100.
- The server field must contain a valid authority and the playlist field must
  contain a valid absolute path.
- Press **Stop and initialize** if a previous session did not return to the
  idle UI.

### QUIC retries five times and exits

- Confirm that UDP/443, not only TCP/443, is open in the cloud security group,
  host firewall, load balancer, and NAT path.
- Confirm that the certificate, QUIC listener, feed route, and media authority
  all match the configured endpoint.
- Check for `handshake_finished`, `request_complete`, and
  `path_first_send`/`path_first_recv` in Logcat.
- Each attempt uses the same algorithm and seed but creates a new feed request,
  run/session ID, and native QUIC session. There is no TCP media attempt after
  the fifth failure.

### Video stalls or remains black

- Check `XPlayerMedia3` for decoder, format, dropped-frame, and stall events.
- Check `XPlayerNative` for the decision, request start, response body, transfer
  completion, and selected representation of the same video/chunk.
- Verify that every DASH Range response contains the exact requested bytes and
  that all representations have a compatible segment timeline.

### Submit is disabled

Tap one of the ten score rows first. **Submit** is deliberately disabled until
a rating is selected. If scoring is not required, disable subjective rating
before starting the campaign.

### Reports do not arrive

- Tap **Manual upload** and check `XPlayerBridge`/`XPlayerUI` logs.
- Verify the report health endpoint and TLS certificate.
- Report files are stored by the receiver's receive date; see the reporting
  guide for the server-side path and health commands.

## Collecting diagnostics

With one Android device connected:

```bash
ANDROID_SERIAL=<serial> ./scripts/capture_xplayer_logs.sh
```

Useful tags are `XPlayerUI`, `XPlayerNetwork`, `XPlayerMedia3`,
`XPlayerBridge`, `XPlayerJNI`, and `XPlayerNative`. Logs intentionally redact
authentication header values, URL credentials/query strings, and media bytes.

See [QoE, ratings, and reports](reporting.md) for report fields and
[Android native player](android-native-player.md) for architecture and
multipath verification.
