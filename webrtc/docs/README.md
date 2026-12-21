# WebRTC Module

WebRTC PeerConnection, media, DataChannel, SFU, signaling, SIP gateway, and native meeting implementation.

WebRTC 协议栈实现，涵盖 PeerConnection、音视频媒体、DataChannel、SFU、信令服务、SIP 网关与原生会议客户端。

## Status

**Status**: Development preview; not production-ready.

The repository contains the in-tree PeerConnection, SaltsNet::ICE, DTLS-SRTP,
DataChannel, RTP/RTCP, SFU and room-service building blocks. Local unit and
loopback end-to-end tests exercise those paths, but they do not establish
production readiness.

The current tree includes authenticated WHIP/WHEP resource endpoints, real ICE
restart and consent freshness, externally configured SFU STUN/TURN servers,
and in-process WSS/HTTPS using CHTTP (`chttp_server` / `chttp_app`) and CNet. The SFU accepts short-lived
HS256 tokens with audience, scope, room/participant binding and one-key
rotation overlap; static bearer tokens remain an explicit migration mode.
Room Service validates the same contract on its control/facade routes and
mints independent, short-lived tokens for each Room-to-SFU command. The
signaling management plane validates the same contract with route-specific
read/write/dangerous scopes. WebSocket peer admission validates a dedicated
join scope and exact room/peer application identity before admitting a
connection. Signed-token trust domains also support bounded exact-token
SHA-256 revocation lists loaded at startup. Signaling also bounds the
first-join deadline, complete WebSocket
message size, per-connection message rate, copied outbox memory, and
post-upgrade connections per direct source address. There is still no public
browser/TURN acceptance matrix, pre-handshake/trusted-proxy admission policy,
or tenant/distributed quota and dynamic revocation enforcement.
Weak-network, capacity, soak and multi-node failure acceptance remain. See
[Production Readiness](./PRODUCTION_READY_SUMMARY.md) for the evidence and
release gates.

## Documentation

| English | 中文 |
|---------|------|
| [Quick Start](./QUICK_START.md) | [快速开始](./guide-zh.md) |
| [Production Deployment](./PRODUCTION_DEPLOYMENT.md) | [生产部署](./guide-zh.md) |
| [Production Readiness](./PRODUCTION_READY_SUMMARY.md) | - |
| [API Reference](./api-en.md) | [API 参考](./api-zh.md) |
| [Guide](./guide-en.md) | [使用指南](./guide-zh.md) |
| [Architecture](./arch-en.md) | [架构设计](./arch-zh.md) |
| [gUIkits Meeting client](../app/meeting/README.md) | gUIkits 原生 Mesh 会议客户端 |
| - | [IVR、会议与 RTC 音视频的 XML 工作流架构](./ivr-worker-architecture-zh.md) |
| - | [IVR 生产化缺口解决方案](./ivr-production-readiness-design-zh.md) |
| - | [IVR 生产化 TODO Checklist](./ivr-production-readiness-checklist-zh.md) |
| - | [IVR 容量报告与告警 Runbook](./ivr-capacity-and-operations-zh.md) |

## Build layers

| Layer | Slate manifest | Responsibility |
| --- | --- | --- |
| RTC core | [common/module.json](../common/module.json) | PeerConnection, RTP/RTCP and SRTP, with separate DataChannel and ICE owner modules. |
| RTC client | [client/module.json](../client/module.json) | WHIP publishing, WHEP subscription, capture, playback and the client HTTP transport. |
| RTC server | [server/module.json](../server/module.json) | WHIP/WHEP sessions with MediaRuntime and the ICE integration API on Windows and Linux. |
| Applications | [app/module.json](../app/module.json) | Desktop Meeting, RoomService, SFU, signaling, IVR and shared control-plane authorization and quotas. |

The client and server use the shared RTC core. Build or install the client
with `--target turbo_media_rtc_client` and the server with
`--target turbo_media_webrtc`. Applications select the libraries they need.
RoomService links its room-state model directly. SFU links its forwarding and
recording runtime, and the signaling application links the signaling SDK.
`app/ivr/` provides reusable IVR targets. `app/ivr_worker/` builds the executable
that uses those targets, and RoomService uses the IVR control protocol.

The three server executables handle termination signals by setting an exit flag.
The application thread stops listeners and drains their resources. SFU closes
WebRTC command admission under the command mutex. Its worker completes all
admitted commands before destroying the peer sessions and exiting. After an
explicit restart the worker can accept new commands again.

For each published track, SFU recording selects the first configured simulcast
layer at start, or the primary SSRC for a single-source track. The same RTP
source feeds its depacketizer for the whole recording. The recorder extends
the 32-bit RTP clock across wraps before producing container timestamps.
The IVR worker reports an unsuccessful exit if media shutdown reports an
unconfirmed detach from the SFU.

The SIP trunk gateway lives in `app/sip_gateway/` and supports up to four
concurrent calls on one SIP listener.
[Gateway usage](../app/sip_gateway/README.md) · [Gateway design](../../docs/design/sip-rtc-gateway.md)

The [DataChannel module](../common/datachannel/module.json) owns DCEP, SCTP and
DTLS. Before cookie validation, the DataChannel owner can reassemble one DTLS
ClientHello of up to 4096 bytes on an installed ICE transport. Reassembly
expires after ten seconds and resets on transport rebind. The Salts DTLS
provider validates the cookie and certificate fingerprint.
The [ICE owner module](../common/ice/module.json) is shared by
PeerConnection and the adapter's ICE integration API. The client keeps its
HTTP transport in `client/http/`. A WebRTC session copies the backend
operation table at construction. The backend still owns its peer and settles
its callbacks before peer destruction returns.

The published `turbo_media_rtc_apps` target retains its static archive for
existing SDK consumers. In-tree applications and their tests use the narrower
targets. The full SDK build compiles the room model and SFU sources for both
the application targets and the compatibility archive so direct archive links
remain valid. Public header names and installation paths stay stable. Recorder
headers are installed by the application archive, and HTTP management headers
are installed by the signaling SDK.

## Features

### ✅ Core Features
- **DataChannel**: P2P data transfer with SCTP
- **ICE Integration**: Complete NAT traversal with STUN/TURN
- **DTLS Encryption**: Secure end-to-end encryption
- **Media Support**: Audio/video with Opus, G.711 (PCMU/PCMA), VP8, VP9, and H.264
- **SDP Parser**: High-performance re2c-based parser
- **Signaling Server**: WebSocket-based signaling

### Implemented but not production-qualified

- **Connection Timeout**: Configurable initial connection timeout
- **ICE Candidate Trickle**: Candidate callbacks and remote candidate import
- **STUN/TURN Configuration**: Multiple server configuration
- **State Monitoring**: Peer and transport callbacks
- **Browser Examples**: Manual interoperability examples, not an acceptance matrix

The legacy `ice_integration_reconnect()` helper remains a retry scheduler.
Applications needing real restart should use
`turbo_peer_connection_restart_ice()` or the conditional WHIP/WHEP trickle-ICE
resource flow; both rotate credentials through the versioned SaltsNet::ICE
restart contract.

## Quick Start

```c
#include "turbo_datachannel.h"

// Create context (client mode)
turbo_dc_config_t config = {
    .is_server = 0,
    .transport = TURBO_DC_TRANSPORT_UDP
};
turbo_dc_context_t *ctx = turbo_dc_context_create(&config);

// Create peer
turbo_dc_peer_t *peer = turbo_dc_peer_create(ctx, "127.0.0.1", 5000, NULL);

// Set callbacks
turbo_dc_peer_on_state(peer, on_state_change);
turbo_dc_peer_on_channel(peer, on_incoming_channel);

// Connect
turbo_dc_peer_connect(peer);

// Create channel after connected
turbo_dc_channel_t *ch = turbo_dc_channel_create(peer, "chat", NULL);
turbo_dc_channel_on_open(ch, on_open);
turbo_dc_channel_on_message(ch, on_message);
turbo_dc_channel_open(ch);

// Send data
turbo_dc_channel_send(ch, "Hello!", 6, 0);

// Cleanup
turbo_dc_channel_close(ch);
turbo_dc_peer_destroy(peer);
turbo_dc_context_destroy(ctx);
```

## Protocol Stack

```
Application
    ↓
DataChannel API
    ↓
SCTP (usrsctp) - Reliable/unreliable messaging
    ↓
DTLS (Salts::Crypto) - Encryption
    ↓
Transport: UDP / TCP / KCP / ICE
```

## Transport Modes

| Transport | Use Case |
|-----------|----------|
| UDP (default) | Direct connection, same network |
| TCP | Firewall-friendly |
| KCP | Lossy networks, reliability needed |
| ICE | NAT traversal, different networks |
