---
title: WebRTC Streaming
description: "Deliver sub-second OvenMediaEngine streams over WebRTC by configuring the WebRTC publisher in Server.xml."
sidebar_position: 24
---

OvenMediaEngine supports WebRTC streaming with sub-second latency.

| | |
|---|---|
| **Container** | RTP / RTCP |
| **Security** | DTLS, SRTP |
| **Transport** | ICE |
| **Error Correction** | ULPFEC (VP8, H.264), In-band FEC (Opus) |
| **Codec** | VP8, H.264, H.265, Opus |
| **Signaling** | Self-Defined Signaling Protocol, Embedded WebSocket-based Server |
| **Default URL Pattern** | `ws[s]://{Host}[:{Port}]/{App}/{Stream}` |

## Configuration

Add `<WebRTC>` under `<Bind><Publishers>` in `Server.xml`:

```xml
<!-- /Server/Bind -->
<Publishers>
    ...
    <WebRTC>
        <Signalling>
            <Port>3333</Port>
            <TLSPort>3334</TLSPort>
            <WorkerCount>1</WorkerCount>
        </Signalling>
        <IceCandidates>
            <!-- Use a specific IP or ${PublicIP}, NOT *.                              -->
            <!-- * advertises every network interface (docker, VPN, etc.) as a         -->
            <!-- candidate, which slows down ICE negotiation on the browser side.      -->
            <!-- ${PublicIP} is auto-resolved via <StunServer> at startup.             -->
            <!-- UDP ICE scales by PORT count: each UDP port is serviced by one thread.  -->
            <!-- Use a port range (~4) to spread UDP ICE across cores.                   -->
            <IceCandidate>${PublicIP}:10000-10003/udp</IceCandidate> <!-- 4 UDP ports = 4 receive threads per advertised IP -->
            <IceCandidate>${PublicIP}:10000/tcp</IceCandidate>   <!-- Direct TCP ICE (RFC 6544) -->
            <TcpRelay>${PublicIP}:3478</TcpRelay>               <!-- TURN relay (WebRTC/TCP via TURN) -->
            <TcpRelayForce>false</TcpRelayForce>
            <TcpIceWorkerCount>1</TcpIceWorkerCount>     <!-- Direct TCP ICE scales with this value -->
            <TcpRelayWorkerCount>1</TcpRelayWorkerCount> <!-- TURN relay scales with this value -->
            <DefaultTransport>udptcp</DefaultTransport>  <!-- udptcp (default) | udp | tcp | relay | all -->
        </IceCandidates>
    </WebRTC>
    ...
</Publishers>
```

### ICE

WebRTC uses ICE for connections and specifically NAT traversal. The web browser or player exchanges the ICE candidates with each other in the signalling phase.

OvenMediaEngine supports three transport types for ICE candidates:

| Type | Configuration | Description |
|---|---|---|
| UDP host | `<IceCandidate>IP:port/udp</IceCandidate>` | Standard UDP, lowest latency, preferred by browsers |
| Direct TCP ICE | `<IceCandidate>IP:port/tcp</IceCandidate>` | TCP connection direct to OME (RFC 6544, passive mode), no TURN relay needed |
| TURN relay | `<TcpRelay>IP:port</TcpRelay>` | Browser connects to embedded TURN server over TCP, works through strict firewalls |

The IP address in `<IceCandidate>` determines which addresses are advertised to browsers as ICE candidates. You can use:

- A specific IP: `<IceCandidate>203.0.113.1:10000-10003/udp</IceCandidate>`
- `${PublicIP}` to auto-detect the public IP via the configured `<StunServer>`: `<IceCandidate>${PublicIP}:10000-10003/udp</IceCandidate>`


:::danger

**Do not use `*` for ICE candidate IP in production.**

When `*` is specified, OvenMediaEngine collects the IP address of every network interface on the host (including Docker bridge interfaces (`172.17.x.x`), VPN adapters, and other internal-only NICs) and advertises all of them as ICE candidates to the browser. The browser will attempt connectivity checks against every single candidate. This significantly increases ICE negotiation time and can cause connection delays or failures when the browser cannot reach those internal addresses.

:::


When no `?transport` query parameter is specified, the behavior follows `<DefaultTransport>` (default: `udptcp`). By default, OME sends UDP and Direct TCP candidates. TURN relay info (`iceServers`) is only included when `?transport=relay` or `?transport=all` is used, or when `<TcpRelayForce>` is `true`.

OvenMediaEngine handles each transport type independently, but they scale across CPU cores differently:

| Configuration | Default | Scaling |
|---|---|---|
| `<TcpIceWorkerCount>` | 1 | Direct TCP ICE (RFC 6544). Connections on one port are distributed across this many threads. |
| `<TcpRelayWorkerCount>` | 1 | TURN relay. Connections on one port are distributed across this many threads. |

**UDP ICE scales by the number of ports.** Each UDP port binds one socket per advertised IP, each serviced by a single thread, so a single UDP port is handled by one thread. To spread UDP ICE across CPU cores, advertise a range of UDP ports:

```xml
<IceCandidate>${PublicIP}:10000-10003/udp</IceCandidate> <!-- 4 UDP ports = 4 receive threads per advertised IP -->
```

Each port in the range is bound separately and assigned to its own thread. Around 4 ports is a good starting point on a multi-core server.

Direct TCP ICE and TURN relay are connection-oriented. A single port accepts many connections that are distributed across `<TcpIceWorkerCount>` / `<TcpRelayWorkerCount>` threads, so those scale on one port without adding ports.

#### Default Transport

`<DefaultTransport>` controls which candidate types are included in the signaling response when the player does not specify a `?transport` query parameter. Valid values: `udp`, `tcp`, `relay`, `udptcp` (default), `all`. See [?transport query parameter](webrtc-publishing.md#transport-query-parameter) for the full mapping.

### Signalling

OvenMediaEngine includes an embedded WebSocket-based signaling server. OvenPlayer supports this signaling protocol out of the box. To use a custom player, implement the signaling protocol described below.

To change the signaling port, update `<Bind><Publishers><WebRTC><Signalling><Port>` in `Server.xml`.

#### Signalling Protocol

The Signalling protocol is defined in a simple way:

![](../images/webrtc-publishing-signalling.png)

To use a player other than OvenPlayer, implement the signaling protocol shown above. After the session is established, clients can send a `change_rendition` command to switch playlist renditions mid-stream. To choose the starting rendition before the first video packets, use the [`?rendition`](webrtc-publishing.md#rendition-query-parameter) query parameter on the signaling URL instead.

## Streaming

### Publisher

Configure `<WebRTC>` under `<Publishers>` in the Application settings:

```xml
<!-- /Server/VirtualHosts/VirtualHost/Applications/Application -->
<Publishers>
    ...
    <WebRTC>
        <Timeout>30000</Timeout>
        <BandwidthEstimation>TransportCC</BandwidthEstimation> <!-- REMB | ALL -->
        <Rtx>false</Rtx>
        <Ulpfec>false</Ulpfec>
        <JitterBuffer>true</JitterBuffer>
        <JitterBufferDelay>
            <Min>20</Min>
            <Max>500</Max>
        </JitterBufferDelay>
        <PlayoutDelay>
            <Min>0</Min>
            <Max>0</Max>
            <Adaptive>false</Adaptive>
        </PlayoutDelay>
        <SendPacing>false</SendPacing>
        <VideoShedding>false</VideoShedding>
    </WebRTC>
    ...
</Publishers>
```

<table><thead><tr><th width="189">Option</th><th width="433.33333333333326">Description</th><th>Default</th></tr></thead><tbody><tr><td>`Timeout`</td><td>ICE (STUN request/response) timeout as milliseconds, if there is no request or response during this time, the session is terminated.</td><td>`30000`</td></tr><tr><td>`Rtx`</td><td>WebRTC retransmission, a useful option in WebRTC/udp, but ineffective in WebRTC/tcp.</td><td>`false`</td></tr><tr><td>`Ulpfec`</td><td>WebRTC forward error correction, a useful option in WebRTC/udp, but ineffective in WebRTC/tcp.</td><td>`false`</td></tr><tr><td>`JitterBuffer`</td><td>Smooths bursty frame delivery by spacing media frames according to their decode timestamps. See below for details.</td><td>`false`</td></tr><tr><td>`JitterBufferDelay`</td><td>The hold range of `JitterBuffer` in milliseconds (`Min` to `Max`). See below for details.</td><td>`20` to `500`</td></tr><tr><td>`PlayoutDelay`</td><td>Hints the minimum and maximum playout delay (in milliseconds, from 0 to 40950) to the player so it keeps a deeper jitter buffer for video. Useful when the network introduces bursty latency and the default low-latency buffer causes hitches. With `<Adaptive>true</Adaptive>`, each session raises its own minimum on a long, lossy path. See below for details.</td><td>`Disabled`</td></tr><tr><td>`SendPacing`</td><td>Spreads bursts larger than a keyframe (a retransmission storm after an outage, a backlog after an ingest stall) at 2.5x the session's media rate. See below for details.</td><td>`false`</td></tr><tr><td>`VideoShedding`</td><td>Stops a congested session's video until the next keyframe when it cannot switch to a lower rendition. See below for details.</td><td>`false`</td></tr><tr><td>`BandwidthEstimation`</td><td><p>Determines which method OvenMediaEngine uses to estimate the bandwidth of the connected player. This bandwidth estimation is required for WebRTC ABR when OME selects and sends an appropriate rendition to the player.</p><p>If <strong>TransportCC</strong> or <strong>REMB</strong> is set, only one method is used. If the default value <strong>All</strong> is set, both methods are included in the SDP offer, and the player operates according to its preference. Most modern browsers use Transport-cc by default in this case. Transport-cc provides more accurate bandwidth estimation.</p></td><td>`All`</td></tr></tbody></table>

#### JitterBuffer

Without the jitter buffer, frames are forwarded to the player as soon as they arrive from the Provider. Any timing jitter introduced upstream (network jitter, encoder bursts, ingest pacing, and so on) is passed straight through to the player, which can result in uneven playback.

When the jitter buffer is enabled, OvenMediaEngine evens out the spacing between frames before sending. The player receives a steady stream and playback runs at a consistent speed. Frames always leave in decode order, so streams with B-frames are not reordered.

Each frame is held at least `<JitterBufferDelay><Min>` after it arrived. A frame that arrives late waits only for what is left of its delay. The hold adapts up to `<Max>` when the source's arrival jitter needs it. In a healthy environment where upstream jitter is already low, the added latency is about `<Min>`.

* **Default `20` to `500`:** the lowest latency, matching upstream OvenMediaEngine.
* **`80` to `500`:** adds 60 ms of extra smoothing slack for heavy multi-rendition workloads (such as a 4K passthrough with ULPFEC alongside a transcoded ladder) if viewers show short freezes without packet loss.

#### PlayoutDelay

`<PlayoutDelay>` asks the player to hold incoming video for at least `<Min>` and at most `<Max>` milliseconds before rendering. A larger minimum gives the player a deeper buffer to absorb network jitter, at the cost of higher end-to-end latency. Both values must be between `0` and `40950`. Omit the `<PlayoutDelay>` element to leave playout timing entirely up to the player.

The hint applies to video only. With a non-trivial `<Min>`, audio may briefly play ahead of video for a few seconds at session start, until the player aligns the two streams. If this initial offset is undesirable, lower `<Min>` or omit `<PlayoutDelay>`.

A `<Min>` of `0` with `<Max>` up to `500` puts Chrome in its "render as soon as possible" mode: frames are shown on arrival with almost no slack, and small timing variations drop frames at the display. A `<Min>` of about `50` avoids that for about 30 ms of extra delay.

##### Adaptive

`<Adaptive>true</Adaptive>` lets each session raise its own minimum when its viewer keeps losing packets on a long path. A retransmission takes about one round trip. Once that is longer than the player buffers by itself, every packet that needs one freezes the picture.

* **When it raises the delay:** the viewer sent retransmission requests in at least 5 different seconds out of the last 10, and the path's base round trip (preferring RTCP Receiver Report RTT, falling back to transport-wide feedback base RTT; expiring after 30 s without a fresh sample) is over 100 ms.
* **What it sets:** the minimum becomes the base round trip + 80 ms (at most 1500 ms), and the maximum stays at least 200 ms above it.
* **When it comes back down:** after 60 s without retransmission requests, at 20 ms per second, slowly enough for the player's audio sync to follow.
* **Other sessions:** short and clean paths keep the configured delay.

* **Use it** when some viewers are far away (another continent, satellite, mobile) and smooth playback matters more to them than the last few hundred milliseconds.
* **Leave it off** when latency is the point (auctions, betting, two-way talk). A viewer's delay may rise to several hundred milliseconds and stay there for at least a minute after the loss stops.
* **Requirements:** `<Min>` and `<Max>` set (`0 <= Min <= Max <= 40950`; non-multiples of 10 ms round up to the 10 ms wire step), the player accepting the playout-delay RTP extension, and RTCP Receiver Reports or transport-wide congestion control (`BandwidthEstimation` `TransportCC` or `All`). When a session negotiates RED+ULPFEC, adaptive per-session playout-delay mutation is kept inactive and the configured static delay is preserved so header extension bytes stay consistent with ULPFEC parity.

#### SendPacing

Without pacing, each session sends whatever is ready at once. After an outage the player asks for every lost packet in one go (hundreds of retransmissions per second of outage), and after an ingest stall the backlog is released at network speed. A link with a small queue in front of the viewer (Wi-Fi, mobile, DSL, a shaped uplink) drops much of such a burst. A retransmission lost that way may arrive too late, and the player then waits for the next keyframe.

With `<SendPacing>true</SendPacing>`, each session paces what it sends:

* **Bursts up to the size of the largest keyframe** (with its parity, at least 64 KB) still go out at once, as before.
* **Anything beyond** is sent at 2.5x the session's media rate, and never below 2.5x the rendition's bitrate.
* **Retransmissions** go ahead of queued media, limited to the media rate.

* **Use it** when viewers can be behind a link with a small queue, which is most viewers on the internet.
* **The cost:** on a path that could take the whole burst, a backlog takes a little longer to drain (at 2.5x the media rate instead of line rate). Retransmissions beyond the media rate are not sent; the player asks again.

#### VideoShedding

A viewer who cannot switch to a lower rendition freezes for as long as the link carries less than the rendition's bitrate. This is a viewer pinned with [`?rendition`](webrtc-publishing.md#rendition-query-parameter), on a playlist without ABR, or already on the lowest rung of an ABR playlist. The link drops packets of every frame, retransmissions compete with new media, and each broken frame stalls the rest of its GOP.

With `<VideoShedding>true</VideoShedding>`, such a session stops its video at the next frame once all of these hold, and resumes at the next keyframe:

* the queue in front of the viewer exceeds 200 ms;
* that queue is still growing, or more than 5% of packets are lost;
* the link's measured capacity is below the stream's rate, or not yet known.

Audio continues. Skipped frames are never numbered, so the player sees no gap and requests nothing. A sudden longer path (jitter, a route change) also looks like a growing queue. It is told apart because its packets arrive bunched instead of spread at a narrow link's rate.

* **Use it** with short GOPs (1–2 s), when viewers pin a rendition or a playlist has no lower rung.
* **Little gain with long GOPs.** Each shed costs up to one GOP of video.
* **With auto ABR,** a session switches down instead and sheds only on the lowest rung.
* **Requirements:** transport-wide congestion control (`BandwidthEstimation` `TransportCC` or `All`). Without it, shedding never triggers.

### Encoding

A WebRTC stream starts when a live source is received and a stream is created. Viewers can play using OvenPlayer or any player that implements the OvenMediaEngine signaling protocol.

WebRTC does not support AAC. When ingesting RTMP with AAC audio, the audio track must be transcoded to Opus.

**H.264 + Opus is the recommended codec combination.** It works across all major browsers including Safari on iOS, which does not support VP8. If you also want to serve VP8 (for example, to reduce CPU usage on devices with hardware H.264 decoding issues), add a VP8 encode track in addition to H.264.

```xml
<!-- /Server/VirtualHosts/VirtualHost/Applications/Application/OutputProfiles -->
<OutputProfile>
    <Name>bypass_stream</Name>
    <OutputStreamName>${OriginStreamName}</OutputStreamName>
    <Encodes>
        <Video>
            <Bypass>true</Bypass>
        </Video>
        <Audio>
            <Codec>opus</Codec>
            <Bitrate>128000</Bitrate>
            <Samplerate>48000</Samplerate>
            <Channel>2</Channel>
        </Audio>
    </Encodes>
</OutputProfile>
```

### Playback

Once a stream is active, play it via OvenPlayer using the following URLs:

| Protocol                 | URL format                                                                                  |
| ------------------------ | ------------------------------------------------------------------------------------------- |
| WebRTC Signalling        | `ws://{OvenMediaEngine Host}[:{Signaling Port}/{App Name}/{Stream Name}[/{Playlist Name}]`  |
| Secure WebRTC Signalling | `wss://{OvenMediaEngine Host}[:{Signaling Port}/{App Name}/{Stream Name}[/{Playlist Name}]` |

If you use the default configuration, you can stream to the following URL:

* `ws://{OvenMediaEngine Host}:3333/app/stream`
* `wss://{OvenMediaEngine Host}:3333/app/stream`

We have prepared a test player to make it easy to check if OvenMediaEngine is working. Please see the [Test Player](../quick-start/test-player.md) chapter for more information.

## WHEP Playback

:::info
WHEP support is maintained in the `ssysm` fork of OvenMediaEngine.
:::

In addition to its WebSocket signalling, the WebRTC Publisher speaks [WHEP (WebRTC-HTTP Egress Protocol)](https://datatracker.ietf.org/doc/draft-ietf-wish-whep/), so any WHEP player (browser libraries, GStreamer `whepsrc`, OBS, etc.) can play a stream. WHEP uses the same signalling port and needs no extra configuration.

| Request | URL | Description |
| ------- | --- | ----------- |
| `POST` | `http(s)://{Host}:{Signalling Port}/{App}/{Stream}[/{Playlist}]?direction=whep` | WHEP endpoint. The body is the player's SDP offer (`Content-Type: application/sdp`). OME answers `201 Created` with the SDP answer, the session URL in `Location`, and an `ETag`. |
| `PATCH` | the `Location` URL | Trickle ICE (`Content-Type: application/trickle-ice-sdpfrag`), answered with `204 No Content`. OME learns the player's addresses from its connectivity checks, so the candidates are not needed. ICE restarts are answered with `422` — start a new session instead. |
| `DELETE` | the `Location` URL | Ends the session (`200 OK`). |
| `OPTIONS` | any of the above | CORS preflight. |

With the default configuration:

* `http://{OvenMediaEngine Host}:3333/app/stream?direction=whep`
* `https://{OvenMediaEngine Host}:3334/app/stream?direction=whep`

The player makes the offer, so OME answers with the player's payload types, `mid`s and RTP header extension IDs, and rewrites each packet it sends to match. A WHEP session carries **one video and one audio track**: OME accepts the first `recvonly` (or `sendrecv`) video and audio `m=` sections that share a codec with the stream, and rejects the others (port `0`). A player may offer audio only or video only. Supported codecs are the same as the WebSocket signalling: H.264 (`packetization-mode=1`), H.265, VP8, AV1 and Opus. For H.264, OME picks the player's `profile-level-id=42e01f` payload if there is one. Simulcast is not used with WHEP.

#### Resilience, ABR and `?rendition=`

WHEP sessions share the same WebRTC publisher resilience features as WebSocket sessions when enabled on the application and offered by the player:

* **RTX & RED/ULPFEC:** RTX is negotiated when `<Rtx>` is enabled and the player offers it. When `<Ulpfec>` is enabled and the player offers both `red` and `ulpfec` (and optionally `rtx` for `red`), OME negotiates RED + ULPFEC (+ RED-RTX) and rewrites both the outer RTP payload type and the inner RED block payload types (plus ULPFEC parity headers). Players that do not offer RED/ULPFEC automatically receive raw RTP packets.
* **TWCC, ABR, SendPacing & VideoShedding:** `transport-wide-cc` (along with `a=rtcp-fb:<pt> transport-cc`) and `abs-send-time` are negotiated when enabled by `<BandwidthEstimation>` and offered by the player, enabling server-side `<WebRtcAutoAbr>`, `<SendPacing>`, and `<VideoShedding>` on WHEP sessions.
* **PlayoutDelay:** `<PlayoutDelay>` (including `<Adaptive>true</Adaptive>` when RED+ULPFEC is not active) is negotiated whenever the player offers the `playout-delay` RTP header extension.
* **Initial rendition (`?rendition=`):** Append `&rendition=<Name>` to the `POST` URL of a playlist (for example `http://{Host}:3333/app/stream/master?direction=whep&rendition=720p`) to start on a specific rendition and pin the session to it (disabling automatic ABR). See [`?rendition` query parameter](webrtc-publishing.md#rendition-query-parameter).

#### Stereo audio

OME sends Opus as it is, so a stereo source stays stereo. For a stereo track, the answer has `a=rtpmap:<pt> OPUS/48000/2` and `a=fmtp:<pt> sprop-stereo=1;stereo=1;...`.

:::warning
Browsers set up their Opus decoder from their **own** SDP. In WHEP that is the player's offer, so a browser player has to add `stereo=1` to the Opus `a=fmtp` line of its offer before sending it, or the browser mixes the audio down to mono:

```javascript
const offer = await pc.createOffer();
// a=fmtp:111 minptime=10;useinbandfec=1  ->  a=fmtp:111 minptime=10;useinbandfec=1;stereo=1
offer.sdp = offer.sdp.replace(/(a=fmtp:\d+ .*useinbandfec=1)/, '$1;stereo=1');
await pc.setLocalDescription(offer);
```
:::

#### Access control, ICE and CORS

* [SignedPolicy](../access-control/signedpolicy.md) and [AdmissionWebhooks](../access-control/admission-webhooks.md) apply to the `POST` URL just like to the WebSocket URL. The close webhook is sent when the session ends (`DELETE`, ICE timeout, or session expiry).
* The `?transport=` query parameter and `<DefaultTransport>` work as described in [WebRTC over TCP](webrtc-publishing.md#webrtc-over-tcp). For `relay`/`all`, or with `<TcpRelayForce>`, the TURN servers are sent as `Link: <turn:...>; rel="ice-server"` headers.
* CORS is set with `<CrossDomains>` in the application's `<Publishers><WebRTC>`. If it is not set, every origin is allowed.

```xml
<!-- /Server/VirtualHosts/VirtualHost/Applications/Application/Publishers -->
<WebRTC>
    ...
    <CrossDomains>
        <Url>*.example.com</Url>
    </CrossDomains>
</WebRTC>
```

#### Example

```bash
curl -i -X POST -H "Content-Type: application/sdp" --data-binary @offer.sdp \
     "http://localhost:3333/app/stream?direction=whep"

HTTP/1.1 201 Created
Content-Type: application/sdp
ETag: "kD2kx9sQb1LmT0aZ"
Location: /app/stream/Xb5...Qe?direction=whep
...

curl -i -X DELETE "http://localhost:3333/app/stream/Xb5...Qe?direction=whep"
```

## Adaptive Bitrates Streaming (ABR)

OvenMediaEngine provides adaptive bitrate streaming over WebRTC. OvenPlayer can also play and display OvenMediaEngine's WebRTC ABR URL.

![](../images/webrtc-publishing-abr-playback.png)

### Create Playlist for WebRTC ABR

You can provide ABR by creating a `playlist` in `<OutputProfile>` as shown below. The URL to play the playlist is `ws[s]://{OvenMediaEngine Host}[:{Signaling Port}]/{App Name}/{Stream Name}/master`.

`<Playlist>/<Rendition>/<Video>` and `<Playlist>/<Rendition>/<Audio>` are linked to encode tracks by `<Encodes>/<Video>/<Name>` or `<Encodes>/<Audio>/<Name>`.


:::warning

It is not recommended to use a \<Bypass>true\</Bypass> encode item if you want a seamless transition between renditions because there is a time difference between the transcoded track and bypassed track.

:::


If `<Options>/<WebRtcAutoAbr>` is set to true, OvenMediaEngine will measure the bandwidth of the player session and automatically switch to the appropriate rendition.

If `<Options>/<WebRtcAudioOnlyFallback>` is set to true, OvenMediaEngine cross-adds any audio-only rendition of the playlist (a `<Rendition>` with no `<Video>`) into every video playlist (codec bucket) that shares its audio codec. A WebRTC player can then switch to the audio-only rendition on the same PeerConnection without renegotiation - for example to keep audio while dropping video bandwidth when the player is in the background. The option is off by default. Automatic ABR never switches to the audio-only rendition; it is reachable only by an explicit rendition change, and a session that has switched to it stays there until the player switches back.

Switching back from audio-only to a video rendition takes effect at that rendition's next keyframe. The switch does not request a keyframe, so video can take up to one GOP (keyframe interval) to resume.

```xml
<Playlist>
    <Name>for webrtc</Name>
    <FileName>master</FileName>
    <Options>
        <WebRtcAutoAbr>true</WebRtcAutoAbr>
        <WebRtcAudioOnlyFallback>true</WebRtcAudioOnlyFallback>
    </Options>
    <Rendition>
        <Name>720p</Name>
        <Video>720p</Video>
        <Audio>opus</Audio>
    </Rendition>
    <Rendition>
        <Name>audio</Name>
        <Audio>opus</Audio>
    </Rendition>
</Playlist>
```

Here is an example play URL for ABR in the playlist settings below. `wss://domain:13334/app/stream/master`


:::info

Streaming starts from the top rendition of Playlist, and when Auto ABR is true, the server finds the best rendition and switches to it. Alternatively, the user can switch manually by selecting a rendition in the player, or start on a specific rendition with the [`?rendition`](webrtc-publishing.md#rendition-query-parameter) query parameter.

:::


```xml
<OutputProfiles>
<OutputProfile>
    <Name>default</Name>
    <OutputStreamName>${OriginStreamName}</OutputStreamName>

    <Playlist>
        <Name>for Webrtc</Name>
        <FileName>master</FileName>
        <Options>
            <WebRtcAutoAbr>false</WebRtcAutoAbr> 
        </Options>
        <Rendition>
            <Name>1080p</Name>
            <Video>1080p</Video>
            <Audio>opus</Audio>
        </Rendition>
        <Rendition>
            <Name>480p</Name>
            <Video>480p</Video>
            <Audio>opus</Audio>
        </Rendition>
        <Rendition>
            <Name>720p</Name>
            <Video>720p</Video>
            <Audio>opus</Audio>
        </Rendition>
    </Playlist>

    <Playlist>
        <Name>for llhls</Name>
        <FileName>master</FileName>
        <Rendition>
            <Name>480p</Name>
            <Video>480p</Video>
            <Audio>bypass_audio</Audio>
        </Rendition>
        <Rendition>
            <Name>720p</Name>
            <Video>720p</Video>
            <Audio>bypass_audio</Audio>
        </Rendition>
    </Playlist>
    
    <Encodes>
        <Video>
            <Name>bypass_video</Name>
            <Bypass>true</Bypass>
        </Video>
        <Video>
            <Name>480p</Name>
            <Codec>h264</Codec>
            <Width>640</Width>
            <Height>480</Height>
            <Bitrate>500000</Bitrate>
            <Framerate>30</Framerate>
        </Video>
        <Video>
            <Name>720p</Name>
            <Codec>h264</Codec>
            <Width>1280</Width>
            <Height>720</Height>
            <Bitrate>2000000</Bitrate>
            <Framerate>30</Framerate>
        </Video>
        <Video>
            <Name>1080p</Name>
            <Codec>h264</Codec>
            <Width>1920</Width>
            <Height>1080</Height>
            <Bitrate>5000000</Bitrate>
            <Framerate>30</Framerate>
        </Video>
        <Audio>
            <Name>bypass_audio</Name>
            <Bypass>True</Bypass>
        </Audio>
        <Audio>
            <Name>opus</Name>
            <Codec>opus</Codec>
            <Bitrate>128000</Bitrate>
            <Samplerate>48000</Samplerate>
            <Channel>2</Channel>
        </Audio>
    </Encodes>
</OutputProfile>
</OutputProfiles>
```

See the [Adaptive Bitrates Streaming](../transcoding/abr.md#adaptive-bitrate-streaming-abr) section for more details on how to configure renditions.

### Multiple codec support in Playlist

WebRTC can negotiate codecs with SDP to support more devices. Playlist can set rendition with different kinds of codec. And OvenMediaEngine includes only renditions corresponding to the negotiated codec in the playlist and provides it to the player.


:::warning

If an unsupported codec is included in the Rendition, the Rendition is not used. For example, if the Rendition's Audio contains aac, WebRTC ignores the Rendition.

:::


In the example below, it consists of renditions with H.264 and Opus codecs set and renditions with VP8 and Opus codecs set. If the player selects VP8 in the answer SDP, OvenMediaEngine creates a playlist with only renditions containing VP8 and Opus and passes it to the player.

```xml
<Playlist>
    <Name>for Webrtc</Name>
    <FileName>abr</FileName>
    <Options>
        <WebRtcAutoAbr>false</WebRtcAutoAbr> 
    </Options>
    <Rendition>
        <Name>1080p</Name>
        <Video>1080p</Video>
        <Audio>opus</Audio>
    </Rendition>
    <Rendition>
        <Name>480p</Name>
        <Video>480p</Video>
        <Audio>opus</Audio>
    </Rendition>
    <Rendition>
        <Name>720p</Name>
        <Video>720p</Video>
        <Audio>opus</Audio>
    </Rendition>
    
    <Rendition>
        <Name>1080pVp8</Name>
        <Video>1080pVp8</Video>
        <Audio>opus</Audio>
    </Rendition>
    <Rendition>
        <Name>480pVp8</Name>
        <Video>480pVp8</Video>
        <Audio>opus</Audio>
    </Rendition>
    <Rendition>
        <Name>720pVp8</Name>
        <Video>720pVp8</Video>
        <Audio>opus</Audio>
    </Rendition>
</Playlist>
```

### Multiple audio tracks

An input can carry several audio tracks, for example one per language from an [SRT encoder with multiple audio tracks](../live-source/srt.md#multiple-audio-track). The transcoder encodes each input audio track with every `<Encodes>/<Audio>` profile, and the tracks made by one profile form one audio variant. By default, a WebRTC rendition sends only one track of its audio variant (the first one, or the one `<AudioIndexHint>` selects).

If `<Options>/<WebRtcMultiAudioTrack>` is set to true, every rendition of the playlist sends every track of its audio variant at the same time. The offer SDP then has one `m=audio` section per track, in the variant's track order, so the player receives each language as its own audio track. All of them share the video's media stream and CNAME. The option is off by default.

```xml
<OutputProfile>
    <Name>multi_audio</Name>
    <OutputStreamName>${OriginStreamName}</OutputStreamName>

    <Playlist>
        <Name>webrtc multi audio</Name>
        <FileName>multiaudio</FileName>
        <Options>
            <WebRtcAutoAbr>false</WebRtcAutoAbr>
            <WebRtcMultiAudioTrack>true</WebRtcMultiAudioTrack>
        </Options>
        <Rendition>
            <Name>source</Name>
            <Video>bypass_video</Video>
            <Audio>opus</Audio>
        </Rendition>
    </Playlist>

    <Encodes>
        <Video>
            <Name>bypass_video</Name>
            <Bypass>true</Bypass>
        </Video>
        <Audio>
            <Name>opus</Name>
            <Codec>opus</Codec>
            <Bitrate>128000</Bitrate>
            <Samplerate>48000</Samplerate>
            <Channel>2</Channel>
        </Audio>
    </Encodes>
</OutputProfile>
```

With an SRT input that has two audio tracks, `ws[s]://{OvenMediaEngine Host}[:{Signaling Port}]/{App Name}/{Stream Name}/multiaudio` sends the video and two Opus tracks.

The option applies only to playlists you define; the default playlist (a URL without a file name) still sends one audio track. It is relayed to edges over OVT like the other playlist options.

#### Telling the tracks apart in the player

The `playlist` notification that OvenMediaEngine sends over the signalling WebSocket describes the audio slots:

* `message.audio_mids` lists the `mid` of each `m=audio` section, in order.
* Each rendition has an `audio_tracks` array in the same order. Entry N describes the track on `audio_mids[N]`, including `audio.language` and `label` (the `<Name>` from the provider's `<AudioMap>`). `audio_track` is still the rendition's selected track.

```json
{
  "command": "notification",
  "type": "playlist",
  "message": {
    "file_name": "multiaudio",
    "audio_mids": ["Hq3dK8", "p0LzWa"],
    "renditions": [
      {
        "name": "source",
        "video_track": { ... },
        "audio_track": { "id": 1, "name": "opus", ... },
        "audio_tracks": [
          { "id": 1, "name": "opus", "label": "English", "audio": { "language": "en", ... }, ... },
          { "id": 2, "name": "opus", "label": "Korean", "audio": { "language": "ko", ... }, ... }
        ]
      }
    ]
  }
}
```

A media element that plays the received `MediaStream` as is may play every enabled audio track at once. To offer a language choice, keep only the selected track enabled:

```javascript
function selectAudio(peerConnection, audioMids, slot) {
  for (const transceiver of peerConnection.getTransceivers()) {
    const index = audioMids.indexOf(transceiver.mid);
    if (index >= 0) {
      transceiver.receiver.track.enabled = (index === slot);
    }
  }
}
```

A disabled track still receives packets, so every audio track uses bandwidth for every player. Switching renditions (manually or with `<WebRtcAutoAbr>`) keeps each language on the same `m=audio` section. If a rendition has fewer audio tracks than another, its extra sections are silent. A player can reject an `m=audio` section it does not want (port 0 in the answer), and OvenMediaEngine does not send that track to it.

#### Synchronization

Every audio track and the video are timestamped from the same input clock. OvenMediaEngine sends an RTCP sender report for each of them and gives them the same CNAME and media stream, which is the information a player needs to align them. How closely they are aligned is up to the browser: a browser may lip-sync the video with only one of the audio tracks and play the others with their own jitter buffer delay. They arrive on the same path with the same packet timing, so they stay close, but the alignment is not guaranteed. A player that needs the audio tracks aligned more tightly can set the same `RTCRtpReceiver.jitterBufferTarget` on every receiver.

## WebRTC over TCP

There are environments where the network speed is fast but UDP packet loss is abnormally high. In such an environment, WebRTC may not play normally. OvenMediaEngine supports two independent mechanisms for WebRTC over TCP:

| Mode | How it works | Configuration |
|---|---|---|
| **Direct TCP ICE** (RFC 6544) | Browser connects directly to OME over TCP, no relay, lower overhead | `<IceCandidate>IP:port/tcp</IceCandidate>` |
| **TURN relay** (RFC 8656) | Browser connects to OME's embedded TURN server over TCP. Useful for browsers or players that do not support Direct TCP ICE (RFC 6544) | `<TcpRelay>IP:port</TcpRelay>` |

Both modes can be enabled simultaneously. When `?transport` is omitted, the behavior follows `<DefaultTransport>` (default: `udptcp`). By default, OME sends UDP and Direct TCP candidates only. TURN relay info (`iceServers`) is not included unless `?transport=relay` or `?transport=all` is used, or `<TcpRelayForce>` is set to `true`.

### Turn on TURN relay server

You can enable the embedded TURN server by setting `<TcpRelay>` in the WebRTC Bind.

> Example : `<TcpRelay>*:3478</TcpRelay>`

OME may sometimes not be able to get the server's public IP on its local interface (e.g. Docker or AWS). Specify the public IP for `Relay IP`. If `*` is used, the public IP obtained from [`<StunServer>`](../configuration/README.md#stunserver) and all IPs from local interfaces are used. `<Port>` is the TCP port on which the TURN server listens.

```xml
<Server version="8">
    ...
    <StunServer>stun.l.google.com:19302</StunServer>
    <Bind>
        <Publishers>
            <WebRTC>
                ...
            <IceCandidates>
                <!-- ${PublicIP} is resolved via <StunServer>. Falls back to all local IPs if STUN fails. -->
                <!-- UDP ICE scales by port count: each port is handled by one thread. -->
                <IceCandidate>${PublicIP}:10000-10003/udp</IceCandidate>
                <!-- Direct TCP ICE (RFC 6544) -->
                <IceCandidate>${PublicIP}:10000/tcp</IceCandidate>
                <!-- TURN relay for clients that do not support Direct TCP ICE -->
                <TcpRelay>${PublicIP}:3478</TcpRelay>
                <TcpRelayForce>false</TcpRelayForce>
                <TcpIceWorkerCount>1</TcpIceWorkerCount>
                <TcpRelayWorkerCount>1</TcpRelayWorkerCount>
            </IceCandidates>
            </WebRTC>
        </Publishers>
    </Bind>
    ...
</Server>
```


:::info

If `*` is used as the IP of `<TcpRelay>` and `<IceCandidate>`, all available candidates are generated and sent to the player, so the player tries to connect to all candidates until a connection is established. This can cause delay in initial playback. Therefore, specifying the `${PublicIP}` macro or IP directly may be more beneficial to quality.

:::



:::info

`<TcpForce>` has been renamed to `<TcpRelayForce>`. The old name is still accepted for backward compatibility. When set to `true`, TURN relay info is always sent to the player even without `?transport=relay`.

:::


### `?rendition` query parameter

The `?rendition` query parameter selects the initial playlist rendition before the first video packets are sent. The value must match a `<Playlist>/<Rendition>/<Name>` in the playlist being played (for example `master` or `auto`), and works on both WebSocket signaling and WHEP URLs.

```
ws[s]://{OvenMediaEngine Host}[:{Signaling Port}]/{App Name}/{Stream Name}/{Playlist Name}?rendition=720p
```

Combine with other query parameters as needed:

```
ws[s]://{OvenMediaEngine Host}[:{Signaling Port}]/{App Name}/{Stream Name}/auto?rendition=Bypass+opus&transport=udp
```

| Behavior | Detail |
|---|---|
| Known name | Session starts on that rendition immediately (no brief spell on the top/first rung). |
| Unknown name | OvenMediaEngine logs a warning and falls back to the first playlist rendition. |
| Auto ABR | Explicit `?rendition` disables automatic ABR for that session so the selection sticks. |
| Mid-session switch | Players can still switch later via the `change_rendition` signaling command (see [Signalling Protocol](webrtc-publishing.md#signalling-protocol)). |

Without `?rendition`, playback still starts from the top rendition of the playlist as described under [Create Playlist for WebRTC ABR](webrtc-publishing.md#create-playlist-for-webrtc-abr).

### `?transport` query parameter

The `?transport` query parameter controls which ICE candidates and TURN relay info (`iceServers`) are sent to the player. The browser/player uses `iceServers` to set up TURN relay; if `iceServers` is not sent, the browser cannot use TURN relay.

| Value | Direct ICE candidates sent | TURN relay info (`iceServers`) sent | Player behavior |
|---|---|---|---|
| (none) / `udptcp` | All configured (UDP + TCP) | No | UDP → Direct TCP (no relay) |
| `udp` | UDP only | No | UDP only |
| `tcp` | Direct TCP ICE only (RFC 6544) | No | Direct TCP only |
| `relay` | None | Yes | TURN relay only |
| `all` | All configured (UDP + TCP) | Yes | UDP → Direct TCP → TURN relay fallback |

When `?transport` is omitted, the behavior follows `<DefaultTransport>` (default: `udptcp`).


:::warning

**Behavior change from previous versions**

In previous versions, `?transport=tcp` sent TURN relay info (`iceServers`) to the player and routed WebRTC/TCP traffic through the embedded TURN server. This behavior has changed:

- `?transport=tcp` now means **Direct TCP ICE** (RFC 6544), a direct TCP connection to OvenMediaEngine without any relay.
- To use TURN relay over TCP (the previous `tcp` behavior), use **`?transport=relay`** instead.

:::



:::info

**Why is `iceServers` not sent by default?**

When the browser receives `iceServers` (TURN server information), it is configured as `iceTransportPolicy: "relay"` internally if no direct candidates are provided, or it will try relay alongside direct candidates if direct candidates are also present. However, some players or environments may have `iceTransportPolicy` pre-set to `"relay"`, which means the browser will **only** use TURN relay even if direct UDP/TCP candidates were provided. To enable the full fallback chain (UDP → Direct TCP → TURN relay), use `?transport=all`, which sends both direct candidates and `iceServers`.

:::



:::info

**Direct TCP ICE vs. TURN relay**

`?transport=tcp` now sends **Direct TCP ICE candidates only** (RFC 6544), not TURN relay. Direct TCP ICE connects the browser directly to OvenMediaEngine over TCP without any relay server. Most modern browsers support RFC 6544 Direct TCP ICE. To force TURN relay over TCP, use `?transport=relay`.

:::


### `<DefaultTransport>` configuration

The `<DefaultTransport>` element sets the transport policy applied when no `?transport` query parameter is present in the URL. Valid values are `udptcp` (default), `udp`, `tcp`, `relay`, and `all`.

```xml
<IceCandidates>
    <IceCandidate>${PublicIP}:10000-10003/udp</IceCandidate>
    <IceCandidate>${PublicIP}:10000/tcp</IceCandidate>
    <TcpRelay>${PublicIP}:3478</TcpRelay>
    <DefaultTransport>udptcp</DefaultTransport>  <!-- udptcp (default) | udp | tcp | relay | all -->
</IceCandidates>
```

| Value | Equivalent to |
|---|---|
| `udptcp` (default) | No `?transport` with `udptcp`: UDP + TCP direct, no relay info |
| `udp` | `?transport=udp` |
| `tcp` | `?transport=tcp` |
| `relay` | `?transport=relay`: relay only |
| `all` | `?transport=all`: UDP + TCP + relay fallback |

### WebRTC over TCP with OvenPlayer

You can restrict playback to Direct TCP ICE by attaching `?transport=tcp` to the play URL:

```
ws[s]://{OvenMediaEngine Host}[:{Signaling Port}]/{App Name}/{Stream Name}?transport=tcp
```

To use TURN relay (useful for environments where direct connections are blocked):

```
ws[s]://{OvenMediaEngine Host}[:{Signaling Port}]/{App Name}/{Stream Name}?transport=relay
```

To enable full fallback (UDP → Direct TCP → TURN relay):

```
ws[s]://{OvenMediaEngine Host}[:{Signaling Port}]/{App Name}/{Stream Name}?transport=all
```

OvenPlayer automatically sets `iceServers` using the TURN server information received via signaling.

### Custom player

If you are using a custom player, set `iceServers` from the signaling response in `RTCPeerConnection`. When using TURN relay (`?transport=relay`), also set `iceTransportPolicy` to `"relay"` to force all traffic through the TURN server. When using `?transport=all` (UDP/TCP direct + TURN relay fallback), omit `iceTransportPolicy` or set it to `"all"` so the browser can use direct candidates first:

```javascript
// ?transport=relay — TURN relay only
myPeerConnection = new RTCPeerConnection({
  iceServers: [
    {
      urls: "turn:Relay IP:Port?transport=tcp",
      username: "ome",
      credential: "airen"
    }
  ],
  iceTransportPolicy: "relay"
});

// ?transport=all — UDP/TCP direct first, TURN relay fallback
myPeerConnection = new RTCPeerConnection({
  iceServers: [
    {
      urls: "turn:Relay IP:Port?transport=tcp",
      username: "ome",
      credential: "airen"
    }
  ],
  iceTransportPolicy: "all"  // default, can be omitted
});
```

When sending `Request Offer` in the [signaling](webrtc-publishing.md#signalling-protocol) phase, if `<TcpRelay>` is configured, OvenMediaEngine includes `ice_servers` in the offer response by default. You can use this information to set `iceServers` in your `RTCPeerConnection`.

```json
{
  "command": "offer",
  "id": 506764844,
  "peer_id": 0,
  "sdp": { "..." },
  "candidates": [
    {"candidate": "candidate:0 1 UDP 2130706431 192.168.0.200 10000 typ host", "sdpMLineIndex": 0},
    {"candidate": "candidate:1 1 TCP 1275068415 192.168.0.200 10000 typ host tcptype passive", "sdpMLineIndex": 0}
  ],
  "ice_servers": [{"credential": "airen", "urls": ["turn:192.168.0.200:3478?transport=tcp"], "user_name": "ome"}],
  "iceServers":  [{"credential": "airen", "urls": ["turn:192.168.0.200:3478?transport=tcp"], "username": "ome"}],
  "code": 200
}
```
