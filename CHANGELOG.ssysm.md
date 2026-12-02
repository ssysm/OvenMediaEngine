# Fork Changelog (`ssysm/OvenMediaEngine`)

This file tracks all features, fixes, CI workflows, and modifications maintained in the `ssysm` fork on top of upstream [`OvenMediaLabs/OvenMediaEngine`](https://github.com/OvenMediaLabs/OvenMediaEngine).

---

## 2026-12-02

### Added
- **WebRTC publisher resilience, ABR, and send-path upgrades** (`438efb39`, `b6843384`, `c7b7629b`, `d4420885`)
  - Part of the changes was ported from [Remboooo/OvenMediaEngine](https://github.com/Remboooo/OvenMediaEngine)
  - **Per-rung pacing & send-path isolation (`438efb39`)**:
    - Added `<Publishers><WebRTC><JitterBufferDelay><Min>` (default `20` ms) and `<Max>` (default `500` ms) with parent-level `0 <= Min <= Max <= 5000` validation (`src/config/items/virtual_hosts/applications/publishers/webrtc_publisher.h`).
    - Added `PaceGroupMap` (`src/modules/pacer/pace_group_map.*`) with per-video-rung packetize worker threads, dedicated per-session send threads with bounded 24,000-packet queue (`src/publishers/webrtc/rtc_session.*`, `rtc_stream.*`), 16 MiB ICE UDP `SO_SNDBUF`/`SO_RCVBUF` (`src/modules/ice/ice_port.cpp`), media-only inline UDP `SendFromToDirect()` (`src/base/ovsocket/socket.*`), and `?rendition=<name>` initial rendition selection for both WebSocket and WHEP sessions.
  - **TWCC packet-train ABR & opt-in congestion controls (`c7b7629b`)**:
    - Upgraded `RtcBandwidthEstimator` (`src/publishers/webrtc/rtc_bandwidth_estimator.*`) with O(log N) prefix-sum packet-train capacity estimation, per-stream 24-bit signed TWCC `reference_time` unwrapping, send-order frame finalization with wrap-aware sequence deduplication, commit-timed ABR settling/backoff, and REMB suppression while TWCC flows.
    - Added opt-in `<Publishers><WebRTC>` settings (all default `false`): `<SendPacing>` (per-session 2.5× token bucket with 1-keyframe burst and RTX preemption), `<VideoShedding>` (drops video to next keyframe on pinned/lowest-rung congestion while keeping audio alive), and `<PlayoutDelay><Adaptive>` (raises per-session min playout delay on sustained high-RTT loss using RTCP RR / TWCC RTT, with `0 <= Min <= Max <= 40950` validation).
    - Increased `MAX_RTP_RECORDS` from `1500` to `8192` (`src/publishers/webrtc/rtc_common_types.h`).
    - Updated `docs/streaming/webrtc-publishing.md`, `docs/configuration/README.md`, and `misc/conf_examples/Server.xml`.
  - **WHEP resilience parity & OpenMetrics v2 WebRTC telemetry (`d4420885`)**:
    - Extended `WhepNegotiator` and `RtcRtpRewriteRule` (`src/publishers/webrtc/whep_negotiator.cpp`, `rtc_rtp_rewrite_rule.*`) to negotiate RED + ULPFEC (+ optional RED-RTX with clock-rate matching), `transport-wide-cc` + `a=rtcp-fb:<pt> transport-cc`, `abs-send-time`, `playout-delay`, and RFC 8285 `/recvonly`→`/sendonly` extmap directions, with inner RED block PT and RFC 5109 ULPFEC PT/extension parity rewriting (preserving raw RTP fallback when RED is not offered).
    - Added lock-free OpenMetrics v2 resilience families (`src/monitoring/openmetrics/webrtc_resilience_metrics.*`, `src/api_server/controllers/v2/metrics/openmetrics_renderer.cpp`) under `stream` and `session` collectors: `ome_{stream,session}_webrtc_rtx_sent_packets_total`, `ome_{stream,session}_webrtc_rtx_dropped_requests_total{reason}`, `ome_{stream,session}_webrtc_ulpfec_sent_packets_total`, `ome_{stream,session}_webrtc_shed_video_frames_total`, `ome_{stream,session}_webrtc_send_queue_dropped_packets_total`, and `ome_session_webrtc_playout_delay_min_seconds`.
- **WebRTC / WHIP ingest hardening for poor uplinks** (`ce8946b9`)
  - Added `<Providers><WebRTC><TransportCc><Enable>` (default `true`), `<FeedbackIntervalMs>` (default `100`, range `10..5000`), and `<PliMinIntervalMs>` (default `1000`) (`src/config/items/virtual_hosts/applications/providers/webrtc_provider.h`, `docs/live-source/webrtc.md`, `misc/conf_examples/Server.xml`).
  - Hardened ingest TWCC SDP negotiation (exact URI & extmap direction, session-level fallback, RFC 4585 wildcard `a=rtcp-fb:*` for GStreamer `whipsink`, and `a=rtcp-rsize` / compound RR fallback) and feedback generation (unwrapped sequence-ordered arrival window, startup/late-packet reordering, deadline-driven flushing via 20 ms provider tick, RFC 3550 padding, malformed chunk rejection).
  - Hardened unrecoverable video loss recovery with non-NACK incomplete-frame deadlines, reorder-window gap detection, per-SSRC bidirectional PLI/FIR cooldown (`KeyframeRequestGate`), capability-gated PLI/FIR sends, and RTP extension parser bounds validation (`src/modules/rtp_rtcp/rtp_packet.cpp`).

### Fixed
- **Pacer decode order, catch-up burst clamping & SRTP key publish race** (`438efb39`): anchored `FramePacer` on DTS with FIFO absolute deadlines, `arrival + delay` cap, backward DTS reset, weak `PaceGroup` timer capture, `_stopping` teardown gating, and atomic `SrtpTransport` adapter publication.
- **RTX / NACK correctness, bounded ULPFEC worker & wire cleanliness** (`b6843384`): fixed `RtpHistory` slot-reuse cache eviction, full multi-seq `ProcessNACK` retransmission with verified sent-log seq, 64-bit monotonic keyframe-cutoff index, 1× measured-rate RTX token bucket, `ReannounceFecPadding`, per-mask-bit `RemapFecSnBase`, independent RED/ULPFEC/RED-RTX capability tracking, off-thread `UlpfecEncodeWorker` (with 3 ms post-frame emit wait and normalized mutable extensions), removed expired `framemarking` extension, and stripped H.264 AUD + timing-only SEI using RBSP unescaping while preserving captions and `pic_struct` SEI.
- **Monitoring session counter drift & deleted stream latency resurrection** (`624c12b1`): added serialized `ReleaseSessions()` in `Monitoring` (`src/monitoring/monitoring.*`, `stream_metrics.h`) and retired-stream gating in `FrameLatencyManager` (`src/monitoring/openmetrics/frame_latency.*`).

---

## 2026-11-29

### Added
- **Fork docs site on GitHub Pages** (`website/`, `.github/workflows/fork-docs-pages.yml`)
  - Fork-only standalone Docusaurus 3.10 site (upstream has no `website/`, and renders `docs/` through the separate `OvenMediaLabs/ovenmedialabs.com` site) that publishes `docs/` unchanged to the fork's GitHub Pages: autogenerated sidebar from `_category_.json`/frontmatter, `docs/README.md` excluded, Mermaid, offline search (`@easyops-cn/docusaurus-search-local`), "Edit this page" links to `ssysm`, strict broken-link checking.
  - Workflow builds on pushes to `ssysm` touching `docs/**`/`website/**` (and manual runs) and deploys with `actions/deploy-pages`; PRs touching the docs are built but not deployed. Site URL follows the Pages configuration (custom domains included, via `actions/configure-pages`), overridable with repository variables `DOCS_URL` / `DOCS_BASE_URL`. Skipped in `OvenMediaLabs`.
  - `fork-ghcr.yml` now also ignores `website/**` and the docs workflow so docs-only pushes don't rebuild the image.
  - Pages source switched from the legacy `ssysm:/docs` branch build (which served raw Jekyll-rendered markdown) to "GitHub Actions". Local preview: `cd website && npm ci && npm start`.

- **WHEP (WebRTC-HTTP Egress Protocol) playback in the WebRTC Publisher** (draft-ietf-wish-whep), alongside the stock WebSocket signalling
  - Endpoints on the existing WebRTC signalling port(s), no extra bind config:
    - `POST http(s)://<host>:<port>/<app>/<stream>[/<playlist>]?direction=whep` (`application/sdp` offer → `201 Created` with SDP answer, `Location`, quoted `ETag`, and TURN `Link: <...>; rel="ice-server"` headers for `?transport=relay|all` / `<TcpRelayForce>`)
    - `PATCH <Location>` (`application/trickle-ice-sdpfrag`): trickle → `204`, `If-Match` mismatch → `412`, ICE restart → `422`
    - `DELETE <Location>` → `200`; `OPTIONS` CORS preflight with `Accept-Post`/`Accept-Patch`; wrong Content-Type → `415`
  - Client-offer negotiation (`WhepNegotiator`): answers with the player's mids, payload types and RTP header-extension IDs; one video + one audio track per session (extra/unsupported `m=` sections rejected with port 0, audio-only/video-only offers supported); H.264 (`packetization-mode=1`, prefers `42e01f`), H.265, VP8, AV1, Opus; RTX when `<Rtx>` is enabled and offered. RED/ULPFEC and simulcast are not negotiated.
  - **Stereo audio**: the Opus answer carries the stream's `OPUS/48000/2` + `sprop-stereo=1;stereo=1` for stereo tracks; Opus is passed through untouched (docs note that browser players must add `stereo=1` to their offer's Opus fmtp).
  - Per-session RTP rewrite (`RtcRtpRewriteRule`): each sent packet (incl. RTX) is mapped from OME's fixed payload types/extension IDs to the player's; un-negotiated extensions become RFC 8285 padding.
  - SignedPolicy / AdmissionWebhooks (incl. redirect, lifetime and close webhook), `?transport=` / `<DefaultTransport>` candidate policy, session expiry and ICE timeout cleanup behave like the WebSocket flow.
  - New optional app config `<Publishers><WebRTC><CrossDomains>` (CORS for WHEP; all origins if unset).
  - New HTTP request timing handler label `whep` (`HttpTimingHandler::Whep`).
  - New files: `src/modules/whep/*` (kept separate from upstream `modules/whip`), `src/publishers/webrtc/whep_negotiator.*`, `rtc_rtp_rewrite_rule.*`, `whep_negotiator_test.cpp`.
  - Docs: `docs/streaming/webrtc-publishing.md` (WHEP Playback section); example: `misc/conf_examples/Server.xml`.

### Changed
- `RtcSession` (`src/publishers/webrtc/rtc_session.*`): treats a rejected (port 0) video section like a rejected audio one (no video sent, playlist still resolved from the offered codec); WebSocket notifications are skipped when there is no signalling session; `RecordRtpSent()` can record the stream's original payload type (RTX history key).
- `RtcApplication::DeleteStream()` releases WHEP sessions instead of calling the WebSocket signalling `Disconnect()`.
- `SessionDescription::UpdateData()` (`src/modules/sdp/session_description.cpp`): rejected `m=` sections (port 0 without `bundle-only`) are left out of `a=group:BUNDLE`/`a=group:LS` (RFC 8843).

---

## 2026-11-27

### Changed
- **Fork GHCR Docker image CI workflow & cached Dockerfile** (`.github/workflows/fork-ghcr.yml`, `Dockerfile.fork`)
  - Switched the `build` job from `ubuntu-22.04` to `[self-hosted, linux, x64]` to build the fork's `linux/amd64` container image on the self-hosted GitHub Actions runner.
  - Configured a persistent named BuildKit builder (`name: ome-fork-builder`, `cleanup: false`) and removed remote `type=gha` cache export/import so Docker layers and cache mounts stay warm locally on the runner across runs.
  - Added fork-only `Dockerfile.fork` (kept separate from upstream `Dockerfile` to avoid merge conflicts) that installs CMake + `ccache` before copying source, pre-builds all third-party dependencies in a cached layer keyed only on `cmake/Versions.cmake`, `cmake/InstallPrerequisites.cmake`, `misc/patches`, and `misc/stubs`, and compiles OME with a persistent BuildKit `ccache` mount (`id=ome-fork-ccache`).

### Fixed
- **glibc < 2.37 & GCC 11 compatibility for `TCP_INFO` min RTT** (`6b2771b1`)
  - Mirrored the frozen Linux UAPI `tcp_info` struct prefix through `tcpi_min_rtt` in `src/base/ovsocket/socket.cpp` so builds on Ubuntu 22.04 / RHEL 9 (where `<netinet/tcp.h>` stops at `tcpi_total_retrans`) compile cleanly while still reading `tcpi_min_rtt` at runtime.
  - Added explicit standard header includes for GCC 11 compatibility (`openmetrics_renderer.cpp`, `src/base/provider/stream.h`, `src/config/config_manager.cpp`, `src/publishers/hls/hls_session.h`, `src/publishers/llhls/llhls_session.h`).

### Added
- **OpenMetrics v2 monitoring endpoints & telemetry** (`2f351212`)
  - Added `/v2/metrics` OpenMetrics 1.0.0 endpoints (`application/openmetrics-text; version=1.0.0; charset=utf-8`) with gzip compression (`Accept-Encoding`) and configurable response caching (`<Managers><API><OpenMetrics><Cache>`):
    - `GET /v2/metrics`
    - `GET /v2/metrics/vhosts/{vhost}`
    - `GET /v2/metrics/vhosts/{vhost}/apps/{app}`
    - `GET /v2/metrics/vhosts/{vhost}/apps/{app}/streams/{stream}`
    - `GET /v2/metrics/vhosts/{vhost}/apps/{app}/streams/{stream}/sessions`
  - Added collector filtering via `?collect[]=` and `?exclude[]=` across `core`, `traffic`, `connection`, `stream`, `queue`, `push`, `session`, `frame_latency`, `session_latency`, and `http`.
  - Added end-to-end frame latency span measurement (`<Modules><Measurements><FrameLatency>` with configurable `<Buckets>`, legacy `<Modules><FrameLatency>` fallback, and OVT publisher `<FrameLatency><Enable>` propagation through OVT packets/depacketizer).
  - Added HTTP/1.1 & HTTP/2 server request timing instrumentation (`<Modules><Measurements><HTTPRequestTiming>`) with query-string sanitization.
  - Added TCP/ICE/RTCP SR RTT and track/session metrics across `ov::Socket`, ICE, RTCP SR, WHIP, and publishers/providers (WebRTC, LLHLS, HLS, OVT, SRT, Thumbnail).
  - Added unit and endpoint tests (`openmetrics_endpoint_test.cpp`, `openmetrics_config_test.cpp`, `openmetrics_core_test.cpp`, `openmetrics_features_test.cpp`, `ovt_frame_latency_test.cpp`, `rtcp_sr_rtt_test.cpp`).

- **MPEG-2 TS / SRT Opus audio ingest** (`2f351212`)
  - Added Opus audio demuxing and PES control-header splitting for MPEG-2 TS and SRT providers (`opus_descriptor.h`, `opus_ts_splitter.*`, `mpegts_depacketizer.cpp`, `mpegts_stream.cpp`).
  - Supports mono and stereo Opus streams (e.g., FFmpeg `-c:a libopus -pes_payload_size 0`) with zero-transcode passthrough to WebRTC via `<BypassIfMatch>`; multichannel and dual-mono tracks are skipped with a warning.
  - Updated `docs/live-source/srt.md` and `docs/live-source/mpeg-2-ts-beta.md`, and added unit tests (`opus_ts_splitter_test.cpp`, `mpegts_opus_test.cpp`).

---

## 2026-11-21

### Added
- **WebRTC multi-audio track publishing (`<WebRtcMultiAudioTrack>`)** (`e1bb4922`)
  - Added `<Options><WebRtcMultiAudioTrack>` playlist option (disabled by default) so each rendition sends every track of its audio variant (e.g., multiple languages) as separate `m=audio` sections sharing the video's media stream and CNAME.
  - Extended WebRTC signaling `playlist` notifications with `audio_mids` and per-rendition `audio_tracks`, supporting client-rejected `m=audio` sections (port `0`) and ABR rendition switching.
  - Propagated the option over OVT signaling and multiplex profiles, exposed it in the REST API (`api/ome.yml`, `src/modules/json_serdes/stream.cpp`), updated `misc/conf_examples/Server.xml` and `Origin.xml`, and documented it in `docs/streaming/webrtc-publishing.md`, `docs/transcoding/abr.md`, `docs/live-source/srt.md`, and REST API docs.
  - Added unit tests in `src/modules/sdp/session_description_test.cpp` and `src/publishers/webrtc/webrtc_test.cpp`.

- **Fork GHCR Docker image CI workflow** (`7e7cb362`)
  - Added `.github/workflows/fork-ghcr.yml` (kept separate from upstream workflows to avoid merge conflicts) to build `linux/amd64` images from the local checkout (`USE_LOCAL=true`) on pushes to `ssysm`, `fork-*` tags, and manual dispatches.
  - Fetches upstream tags to stamp `src/main/git_info.h` and publishes images to `ghcr.io/<owner>/ovenmediaengine` (`latest`, `ssysm`, tag, and `sha-*`). Skipped in `OvenMediaLabs`.
