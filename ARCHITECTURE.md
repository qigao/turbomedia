# TurboMedia 2.0 Architecture

TurboMedia 2.0 is a C11/C++17 multimedia runtime with one build graph, explicit
ownership, bounded resources, fail-fast configuration, and platform-selected
capabilities.

When documentation and code disagree, the Slate graph, public headers, and
runtime behavior are the source of truth.

## 1. Architectural rules

1. **One build graph.** Callers do not select a product profile. The target
   platform determines which capabilities exist.
2. **Ownership is explicit.** Network objects, queues, media buffers, runtime
   graphs, and sessions have one owner.
3. **Resources are bounded.** Queues, packet sizes, retained media duration,
   graph nodes, and transport capacities have hard limits.
4. **Unsupported paths fail immediately.** Missing SDKs, cache entries,
   toolchains, codecs, or platform capabilities are errors.
5. **No compatibility fallback.** TurboMedia does not silently switch backend,
   dependency source, transport, or platform behavior.

## 2. Platform capability model

| Platform | Capability set |
| --- | --- |
| Linux | shared media + device I/O + RTC client + desktop services/apps |
| Windows | shared media + device I/O + RTC client + desktop services/apps |
| Android | shared media + device I/O + RTC client + mobile adapter |
| macOS | shared media + device I/O + RTC client |
| iOS | shared media + device I/O + RTC client + mobile adapter |

Desktop services are enabled only when the target system is Linux or Windows.
This is an internal platform capability, not a user-selectable build mode.

```mermaid
flowchart TB
  Platform["target platform"]

  Shared["Shared media/runtime
Core · Crypto
Codec · Muxer · Demuxer · Transport · RTSP
SDP · DataChannel · RTC · WebRTCSignaling"]

  Device["Device/client capability
ClientProcessing · Player · RTCClient
TurboMedia Capture/Playback"]

  Desktop["Linux/Windows capability
Server · Streamer · StreamGraph Media · ServerRTSP
WebRTC facade · Room/SFU/IVR apps"]

  Mobile["Android/iOS capability
mobile adapters"]

  Platform --> Shared
  Shared --> Device
  Platform --> Desktop
  Platform --> Mobile
```

## 3. Shared media core

### Source layout

| Directory | Responsibility |
| --- | --- |
| `media/` | Codecs, containers, player, client processing, and media runtime |
| `device_io/` | Native device capture, PCM playback, and Android/iOS integration |
| `sip/` | SIP signaling and client, SDP, RTP/RTCP, RTP ICE, and voice SDK tests |
| `streaming/` | CNet and HTTP adapters, RTSP, desktop RTSP server adapter, and HLS/DASH/RTMP/HTTP-FLV streamers |
| `webrtc/` | RTC and DataChannel libraries, signaling, and RTC applications |

Muxer and demuxer share format code in `media/containers/common/`.
`turbo_media_transport` provides the CNet, HTTP, and URL adapters.
The layout follows the existing build domains and preserves installed header
paths and platform availability. Source tools and CI path
filters use the new paths. The directory moves and build-path changes can be
reverted together without migrating user data or configuration.

SIP signaling depends on the shared Salts core, containers, crypto and threads.
The SIP client composes it with the shared transport and audio codec targets.
WebRTC and streaming adapters use the media server runtime to publish and
subscribe to sources. Each protocol module owns its wire state and builds its
targets from its module.json.

### Components

The shared layer is always built.

- `turbo_media_runtime` owns the media-source registry, tracks, frame
  publishing, and subscriptions. Its desktop build also owns server runtime
  and protocol session state.
- `turbo_media_codec` owns codec-facing conversion.
- `turbo_media_muxer` / `turbo_media_demuxer` own container boundaries.
- `turbo_media_transport` owns the shared network adapters.
- `turbo_media_sip` owns SIP signaling. `turbo_media_rtp` owns media packet I/O.
- `turbo_media_rtsp` owns protocol parsing/session logic.
- FFmpeg types do not enter the public media ABI.

`media/containers/common/codec_helpers` remains internal to the classic
muxer/demuxer/streamer path. StreamGraph keeps native FFmpeg packet/frame timing
inside its own graph.

## 4. Device and local media path

The `device_io` module groups [Capture/Playback](device_io/capture_playback/README.md)
and [mobile integration](device_io/mobile/README.md). Capture/Playback owns
native devices and exports the `turbo_media_capture_playback` library. The
mobile targets integrate it with Android and iOS platform services.

```mermaid
flowchart LR
  Capture["Capture"]
  Processing["ClientProcessing"]
  Queue["bounded queues"]
  Codec["Codec / FFmpeg"]
  Playback["Playback"]

  Capture --> Processing --> Queue --> Codec --> Playback
```

`turbo_media_client_processing` owns processing lifecycle and bounded queues.
`turbo_media_player` combines container/codec logic with playback.
Mobile platform adapters delegate native device lifetime to Capture/Playback.

### SIP voice

The SIP transaction owner advances signaling through `sip_transport_t`. The
media owner binds its own RTP/RTCP endpoints and uses the addresses and payload
types selected by SDP. SIP retransmission and media playout each keep their own
timers and queue budgets. A call handle coordinates dialog events, media start
and stop, and resource drain across the two owners.

`SIP`, `RTP`, `SDP`, and `AudioCodec` can be installed together as static
components. PCM is the device boundary. Apps can supply their own audio I/O or
use `turbo_media_capture_playback`. SIP code links `turbo_media_sip`; media packet code links
`turbo_media_rtp`.

`sip_registration_poll` drives REGISTER retries and renewal from the signaling
owner, with the existing UAC transaction handling retransmissions and timeout.
Keep the agent and transport context alive until the registration object is
destroyed. It keeps a single Call-ID, increments CSeq, and uses the confirmed
Contact lifetime for scheduling. Digest hashes and nonce generation come from
`Salts::Crypto`. The SIP transaction layer retains the transport callback boundary.
The registration uses SHA-256 when offered and supports legacy MD5 and `qop=auth`.
Digest registration, UTF-8 MESSAGE, and PCMU audio use the loopback registrar and
separate signaling and media UDP ports in tests.

`turbo_media_sip_client` composes `SIP`, `SDP`, `RTP` and `AudioCodec` behind
one account handle and one current call. It owns registration and call state,
codec instances, RTP time and the RTCP report schedule. The application owns
signal routing, media endpoints, playout timing and device I/O. The two
transport interfaces can be combined with direct RTP or a separate media owner
with ICE. Callbacks borrow packet and PCM storage until they return.

The client drives transaction deadlines and I/O from one application owner.
The low-level agent can continue to use native timers. An owner-driven agent
admits up to 64 client and 64 server transactions, while the client holds
32 application request slots. Pending or rejected operations surface a status
at admission or a final event. Initial UAC send failure rolls back the
transaction. Client destruction aborts outstanding local transactions and
closes prepared media. Peer-visible BYE and unregister have explicit operations.
Windows packages the client as a DLL with explicit C exports for registration,
call control, voice media, and SIP MESSAGE. The DLL links RTP and the voice
codecs internally. SIP and SDP remain public dependencies because the callbacks
use their types. The install component stages the resolved runtime DLLs.
Other platforms retain the static client and its link dependencies. The platform
split keeps the existing static delivery path and lets Windows applications
deploy one TurboMedia client DLL. The application still owns both transports
and can link the low-level components separately.

Windows applications moving from the static client rebuild against
`turbo_media_sip_client` from a fresh SDK prefix and deploy the DLLs from that
prefix together. To roll back, restore the previous SDK and rebuild its
consumers. The transport callback contract and media formats carry over.

The generic SDP answer builder uses offer order, rejects incompatible media
sections by setting port zero, and uses the offered payload mapping. The RTC
PeerConnection already computes its WebRTC-specific answer and calls the
serializer with the negotiated SDP.

`turbo_media_rtp_ice` is an optional transport for an RTP/RTCP-mux media session.
The application owns the media thread and drives the existing SaltsNet ICE agent.
Gathering and connectivity checks are synchronous on that owner. SDP carries the
credentials, candidates and default address; SIP carries the SDP as its body.
Media receive borrows the packet for the callback, and send borrows the packet
until local transport completion. Checked destroy retains the transport when
draining fails. This keeps the ICE agent independent of SIP transactions and
avoids a second networking worker in the adapter. Existing direct UDP callers
continue to link the standalone RTP and SIP components. Media SDP now retains the
connection address, which changes the SDP struct ABI and requires consumer rebuilds.

## 5. RTC and WebRTC

The shared WebRTC subtree provides:

- `turbo_media_sdp`
- `turbo_media_datachannel`
- `turbo_media_rtc`
- `turbo_media_rtc_client`
- `turbo_media_webrtc_signaling`

RTC owns RTP sessions, RTCP feedback, NACK, TWCC, simulcast, jitter, SRTP, the
media engine, and PeerConnection state. Owner-driven polling advances ICE, DTLS, SRTP,
DataChannel transport, and timers.

```mermaid
flowchart LR
  SDP["SDP"]
  RTP["turbo_media_rtp"]
  ICE["SaltsNet::ICE"]
  DTLS["DTLS"]
  SRTP["libSRTP"]
  DC["DataChannel / SCTP"]
  RTC["turbo_media_rtc"]
  Client["RTCClient"]
  Desktop["Linux/Windows WebRTC facade"]

  SDP --> RTC
  RTP --> RTC
  ICE --> RTC
  DTLS --> RTC
  SRTP --> RTC
  DC --> RTC
  RTC --> Client
  RTC --> Desktop
```

The Linux/Windows WebRTC facade additionally integrates desktop
`ServerRuntime`. Android/macOS/iOS do not create that target.

RTC, SIP media, StreamGraph, and the recorder use the packet ABI from
`turbo_media_rtp`. Keeping both serializers would require callers to choose
between incompatible packet layouts with the same symbol. The common packet type
keeps opaque extension bytes and exposes decoded one-byte extensions for RTC.
Parsing borrows the source buffer. After serializing in place, callers parse
again to refresh views before using the packet.

Applications upgrading from the old `Transport` entry points migrate to
`<turbo_rtp_packet.h>` and `rtp_packet_parse` and rebuild against the new
component targets. Roll back by rebuilding and deploying the previous SDK and
its callers together. The wire packet format and stored media require no migration.

## 6. Streaming and desktop services

`streaming/rtsp` owns the RTSP parser and sessions on all supported platforms.
On desktop platforms its server adapter connects RTSP sessions to the source
runtime in `media/runtime`.

RTSP, WebRTC, and StreamGraph share runtime handles and call the same media-source
and server APIs. Two shared libraries gave the server runtime a separate binary
dependency on the source registry. A single `turbo_media_runtime` library
provides both APIs to these callers and removes one desktop shared library.
The registry and session lifecycles, C headers, and error semantics carry over.
The server API is available on Windows and Linux.

Consumers migrating from `turbo_media_core` or `turbo_media_server` link
`turbo_media_runtime` and rebuild against the new SDK. Use a clean install
prefix to verify the shipped set. To roll back, rebuild and deploy the previous
SDK and its callers together. Existing media and configuration remain valid.

Linux and Windows additionally build:

- `turbo_media_streamer`
- `turbo_media_streamgraph_media`
- `turbo_media_server_rtsp`
- `turbo_media_webrtc`
- RoomService / SFU / IVR / signaling applications

RulesForge is required only for this desktop capability.

### Streamer

`turbo_media_streamer` provides HLS, DASH, RTMP, and HTTP-FLV on top of the
shared codec/container/transport graph.

### StreamGraph Media

`turbo_media_streamgraph_media` lowers v2 YAML to an immutable StreamGraph
program. The adapter executes the program on the owning thread through CFlow.
It binds each track to ordered sink edges. FFmpeg or Runtime/RTP owns media
buffers, format negotiation, and drain.

The [monitoring console design](docs/design/monitoring-console-zh.md) describes
an application that uses StreamGraph for program video and manages source health,
operator alerts, and recording independently.

```mermaid
flowchart TB
  YAML["StreamGraph v2 YAML"]
  Program["Immutable StreamGraph program"]
  CFlow["CFlow execution"]

  FFIn["FFmpeg input"]
  Graph["decode → filter → encode"]
  Output["mux / output"]

  Runtime["runtime/RTP input"]
  Relay["relay / transcode"]

  YAML --> Program --> CFlow
  CFlow --> FFIn --> Graph --> Output
  CFlow --> Runtime --> Relay
```

The application owns scheduling between graphs and manages failure recovery.

## 7. Mobile adapters

`device_io/mobile` selects adapters only from target platform:

- Android → `device_io/mobile/android`
- iOS → `device_io/mobile/ios`

There is no mobile-only compatibility build. The normal platform build must
configure, compile, and install the same TurboMedia graph.

## 8. Build, install, and package export

Stage a target SDK with `slate install --preset release --components runtime,dev --prefix out/sdk`. A consuming project's `slate.json` lists the installed package metadata, and its module declares the target in `public.deps` or `private.deps`.

```json
{
  "env": ["TURBOMEDIA_ROOT"],
  "libraries": [
    "${envPath:TURBOMEDIA_ROOT}/share/slate/turbo_media_rtc/pkg.json",
    "${envPath:TURBOMEDIA_ROOT}/share/slate/turbo_media_datachannel/pkg.json"
  ]
}
```

Availability follows the selected platform. The SDK carries the runtime files, include paths and link inputs used by its exported targets.

## 9. CI contract

The only native qualification dimension is platform:

```text
Linux
Windows
Android arm64-v8a
macOS arm64
iOS device/simulator   # tracked until native path is ready
```

Each platform follows:

```text
restore locked split SDKs
→ install the product manifest using vcpkg-cache master
→ export the media SDK with Slate
→ build
→ test where executable
→ install
```

The shared action selects the vcpkg tool, overlay ports and triplets.
The product runs vcpkg install using the shared tool's absolute path.
A cache miss builds the requested package from source. SDK restoration,
integrity checks and build failures stop the job.

## 10. Media dependency cache

TurboMedia owns product-specific media recipes:

```text
vcpkg-overlays/ffmpeg
vcpkg-overlays/x265
vcpkg-overlays/libsrtp
```

TurboMedia platform builds install the product manifest using shared overlays
from [vcpkg-cache master](https://github.com/qigao/vcpkg-cache/tree/master).
The platform and FFmpeg workflows use the product manifest. Full-source RTSP
TSan uses the shared foundation manifest. Each job restores and saves a files
cache scoped by manifest and target/host triplets. vcpkg checks the exact ABI
of each package. The cache revision is a content key, never a checkout ref.

```mermaid
flowchart LR
  Recipe["TurboMedia media recipes"]
  Shared["vcpkg-cache master"]
  Install["vcpkg manifest install"]
  Build["TurboMedia platform build"]

  Recipe --> Install --> Build
  Shared --> Install
```

## 11. Dependency direction

```mermaid
flowchart TB
  Salts["Salts / SaltsUtils"]
  SaltsNet["SaltsNet"]
  CHttp["CHttp"]
  Rules["RulesForge"]
  Media["TurboMedia shared media"]
  Device["Device / RTC client"]
  Desktop["Linux/Windows services"]

  Salts --> Media
  SaltsNet --> Media
  CHttp --> Media
  Media --> Device
  Media --> Desktop
  Rules --> Desktop
```

TurboDB/Orm is not a hidden runtime dependency of TurboMedia. If an application
uses a database driver, that choice remains explicit outside the media runtime.

## 12. Evidence boundary

Local CI proves repository build/install behavior for the named platform. It
does not substitute for deployment evidence such as browser/TURN interoperability,
capacity, soak, or multi-node failure testing.

Tracked external evidence includes:

- #17 — browser + TURN-only public acceptance
- #44 — capacity/backpressure/long-soak baseline
- #45 — multi-node failure, rolling upgrade, reconciliation

## 13. Follow-up roadmap

- #35 — unified cross-platform build matrix
- #46 — multi-track/extensible Runtime/RTP codec model
- #47 — structured multi-input/filter graphs
- #48 — per-output track/transcode policy
- #49 — bounded transactional runtime graph reconfiguration
- #50 — cross-platform media-processing kernel
- #51 — production SIP/WebRTC live client

## 14. Related documents

- [Orbit StreamGraph media adapter](https://github.com/qigao/Orbit/tree/master/streamgraph/media)
- `webrtc/docs/README.md`
- `README.md`
