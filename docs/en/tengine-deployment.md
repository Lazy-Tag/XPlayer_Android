# Tengine Deployment

English | [中文](../zh-CN/tengine-deployment.md)

### Service topology

Serve two explicitly separated transports on the standard port:

```text
Android XQUIC ── HTTP/3 / QUIC ── UDP/443 ── Tengine QUIC process
Browser/admin ───── HTTPS/TCP ─── TCP/443 ── Tengine TCP process
Report API ───────── HTTPS/TCP ─── TCP/443 ── local receiver:8444
```

UDP and TCP use independent Tengine master/worker processes. The Android test
runner uses only HTTP/3/QUIC for feed and media. On startup failure it rebuilds
the QUIC attempt for the same algorithm and seed, up to five total attempts;
it never enters the TCP service. `/v1/xplayer/report`, its health endpoint,
and its aggregate statistics endpoint are control-plane proxies only. Media
paths never pass through the report receiver.

### Pinned source

Deployment scripts pin and verify:

| Component | Version/commit |
| --- | --- |
| XQUIC | `aca19f9f56bf1340746236593da8828c767516a4` |
| Tengine | `fefc1e39c512c5fae3abff88e9c6041e4669e08f` |
| Tongsuo | `8.4.0` |

Archive SHA-256 values:

```text
Tengine  8fc008403fb4e6e036164b4b7565321eae21763c48da830765c350e73b6f659c
Tongsuo  57c2741750a699bfbdaa1bbe44a5733e9c8fc65d086c210151cfbc2bbd6fc975
```

Build trust boundary:

1. the coordinator archives the exact XQUIC commit;
2. a Linux build host compiles `libxquic.so` against the pinned Tongsuo;
3. only a shared library that passes hash, symbol, and focused policy checks is
   returned to the coordinator;
4. the target builds Tengine and Tongsuo from official pinned archives;
5. the deployment payload contains public XQUIC headers, the Tengine module
   patch, and the shared library, but no checkout, build cache, or private key.

### Build the XQUIC shared library

```bash
SOURCE_HOST=builder.example.net \
REMOTE_BUILD_ROOT=/srv/xplayer-build/xquic \
ARTIFACT_DIR="$PWD/build/tengine-xquic" \
  scripts/build_xplayer_tengine_xquic_on_devbox.sh
```

The script verifies the commit, input fingerprint, dynamic symbols, Tongsuo
version, and focused policy test. Use the artifact from `ARTIFACT_DIR`; do not
replace it with an unverified shared object.

### Build and deploy Tengine

Requirements:

- an x86-64 Linux target;
- build-essential, CMake, and basic development tools;
- a readable media document root;
- a TLS certificate and private key;
- inbound UDP/443 for the Android media path, plus TCP/443 when browser,
  administration, or report proxy traffic is deployed;
- `CAP_NET_BIND_SERVICE` granted only to the immutable Tengine binary.

Review a dry run first:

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

Deploy after reviewing the plan:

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

Deployment uses immutable releases and an atomic `current` symlink:

```text
<REMOTE_ROOT>/releases/<immutable-id>/
<REMOTE_ROOT>/current -> releases/<immutable-id>
```

The certificate and key are referenced by absolute path and are never copied
into a release.

### Scheduler and transport parameters

`xquic_xplayer_profile on` configures CUBIC, multipath, ACK scheduling,
scheduler extensions, deadline reinjection mode 2, standby probing, 1200-byte
packets, and the associated ACK parameters used by the experiment. The module
consumes `x-amphi-video-index` and `x-chorus-expected-time-us` on each request.

Default scheduler:

```bash
SCHEDULER=minrtt scripts/deploy_xplayer_tengine_to_aliyun.sh
```

Chorus experiment:

```bash
SCHEDULER=chorus scripts/deploy_xplayer_tengine_to_aliyun.sh
```

Do not treat configuration text alone as proof of Amphi multistream or
threshold/deadline reinjection. Device verification must correlate client
`path_first_send/path_first_recv`, request headers, multistream traces,
scheduler decisions, and reinjection counters.

### Runtime status

```bash
TARGET_HOST=media.example.net \
REMOTE_ROOT=/srv/xplayer-tengine \
  scripts/verify_xplayer_tengine_canary.sh

ssh media.example.net \
  '/srv/xplayer-tengine/xplayer_tengine_service.sh status'

ssh media.example.net \
  '/srv/xplayer-tengine/xplayer_tengine_service.sh restart'
```

A healthy deployment requires:

- valid QUIC and TCP PID files pointing to the expected masters;
- one worker below each master;
- listening UDP/443 and TCP/443 sockets;
- dynamic XQUIC symbols matching the release manifest;
- successful feed, MPD, and explicit Range probes with expected lengths.

### Log limits

The service manager bounds and rotates logs independently:

| Log | Per-file limit | Copies |
| --- | ---: | ---: |
| `xquic.log` | 24 MiB | 5 |
| `access-quic.log` | 8 MiB | 3 |
| `access-tcp.log` | 16 MiB | 3 |
| each error log | 8 MiB | 3 |

The verifier also enforces a 384 MiB aggregate ceiling. Add disk monitoring
and alerts for production deployments.

```bash
ssh media.example.net \
  'tail -F /srv/xplayer-tengine/logs/error-quic.log \
           /srv/xplayer-tengine/logs/error-tcp.log \
           /srv/xplayer-tengine/logs/xquic.log'
```

### Endpoints and TLS

Recommended endpoints:

```text
https://media.example.com/v1/xplayer/feed
https://media.example.com/resource/videos/...
https://media.example.com/v1/xplayer/feed-4k
https://media.example.com/resource-4k/videos/...
https://media.example.com/v1/xplayer/report
https://media.example.com/v1/xplayer/report/statistics
```

An experimental IP endpoint requires a certificate with the matching IP SAN.
Production should use DNS, a trusted CA, and full certificate verification.
Never disable TLS verification in an Internet-facing client, and never place
the private key in build artifacts or immutable releases.
