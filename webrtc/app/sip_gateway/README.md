# SIP ↔ WebRTC gateway

`sip_gateway` bridges bidirectional mono audio and optional H.264 video between authenticated browser sessions and a dedicated IPv4 SIP trunk. One SIP agent owns the trunk and its dialogs. Each active call has its own browser session, RTC control owner and RTP/RTCP sockets. See the [gateway design](../../../docs/design/sip-rtc-gateway.md).

SIP signaling defaults to UDP. Trunk media uses 20 ms G.711 frames over RTP/AVP with separate RTP and RTCP ports. It defaults to PCMU/8000. Set `TURBOMEDIA_SIP_GATEWAY_TRUNK_CODEC=pcma` for a PBX trunk using PCMA/8000. Set it to `pcmu` to select the default explicitly. The setting applies to incoming and outgoing calls. If the trunk shares no speech codec, an incoming call receives SIP 488 at answer time. [RTP audio profile](https://www.rfc-editor.org/rfc/rfc3551.html#section-6)

The Request-URI username of an inbound INVITE must match the configured DID. Configure the PBX to source SIP from the configured trunk IP and advertise media at the same IP. SIP/UDP also requires the configured source port. The gateway handles one configured DID and outbound number with a shared operator token.

The browser uses one `sendrecv` audio media section with ICE candidates in the initial SDP and DTLS-SRTP. The gateway selects the first offered codec from PCMU, Opus, and PCMA in that order. RTC codec selection is independent of the trunk profile. Each Opus call resamples in both directions and splits incoming audio into 20 ms frames for SIP. Each media direction holds up to eight frames for an Opus call. [Opus RTP format](https://www.rfc-editor.org/rfc/rfc7587.html)

## Video calls

Set `TURBOMEDIA_SIP_GATEWAY_VIDEO=1` to enable video. Offer one additional `sendrecv` track with `rtcp-mux` bundled with audio. Both legs use H.264 Constrained Baseline Level 3.1, `profile-level-id=42e01f`, `packetization-mode=1`, and in-band SPS/PPS. The SIP trunk uses a separate `RTP/AVP` video media section with RTCP on the next port. The gateway relays the encoded payload and assigns each leg its own RTP payload type, SSRC and sequence space. [RFC 6184](https://www.rfc-editor.org/rfc/rfc6184.html) · [RFC 7742](https://www.rfc-editor.org/rfc/rfc7742.html#section-6.2)

Use `setCodecPreferences` before creating the initial browser offer.

```js
const video = peer.addTransceiver(videoTrack, { direction: "sendrecv" });
const h264 = RTCRtpSender.getCapabilities("video").codecs.filter(codec => {
  const fmtp = codec.sdpFmtpLine?.toLowerCase() ?? "";
  return codec.mimeType.toLowerCase() === "video/h264"
    && fmtp.includes("profile-level-id=42e01f")
    && fmtp.includes("packetization-mode=1");
});
if (!h264.length) throw new Error("This browser lacks the SIP gateway H.264 profile");
video.setCodecPreferences(h264);
```

Send a video offer with `dial` or `accept` when both endpoints are expected to use video. If the browser requests video and the trunk declines it, the outbound call ends with code 488 after ACK and BYE. A SIP ingress with incompatible video receives 488 when the browser requests video. Use an audio-only offer to accept a SIP call as audio-only. Video is negotiated in the initial offer and answer. The gateway requests a browser keyframe after media starts. SIP video uses periodic RTCP reports and in-band keyframes for recovery.

## Build and run

```sh
slate install --preset release --target sip_gateway --components runtime --prefix out/sip-gateway
slate test --preset release --filter turbo_media_test_sip_gateway
```

Set `TURBOMEDIA_SIP_GATEWAY_TOKEN` to an operator secret of 32 to 256 characters and pass the browser application's exact origin. With `CERT KEY` and a SaltsCNet SDK that provides automatic server profile selection, the gateway defaults to `auto` and Salts Crypto selects the WSS transport from the deployed credentials at startup.

| Deployed server credentials | WSS transport |
| --- | --- |
| RSA or ECDSA P-256 certificate and key | Standard TLS 1.2 or 1.3 |
| One SM2 certificate and key | RFC 8998 ShangMi TLS 1.3 |
| SM2 signing and encryption certificates and keys | TLCP 1.1 |

Set `TURBOMEDIA_SIP_GATEWAY_TLS_PROFILE` to `standard`, `shangmi13`, or `tlcp11` to require a particular profile. The pinned SaltsCNet 0.1.32 SDK defaults to `standard` and supports these three profiles. Builds with automatic selection also accept `auto`.

Pass PEM files. For TLCP, put the signing certificate first, the encryption certificate second, and then the issuers in `CERT`. Put the matching signing key first and encryption key second in `KEY`. Use a client that supports the resulting protocol and trusts the certificate. Direct Chrome WSS with standard TLS uses a SaltsCNet SDK built with the shared GmSSL GREASE and ALPN fixes. For an SDK built before those fixes, terminate WSS at a reverse proxy on the same host and start the gateway without `CERT KEY`. Bind its WebSocket listener to `127.0.0.1` and proxy `/call` over HTTP/1.1 with the WebSocket upgrade and the original `Origin` header.

Set `TURBOMEDIA_SIP_GATEWAY_STUN` to an optional `stun:host:port` server and `TURBOMEDIA_SIP_GATEWAY_TURN` to an optional `turn:user:password@host:port` UDP relay. Configure the browser's `RTCPeerConnection` separately with the TURN URL, username and credential when the browser needs relay candidates. Supply the gateway credential through its process environment.

Set `TURBOMEDIA_SIP_GATEWAY_CALLS` to a number from 1 to 4 to set the concurrent call limit. The default is 1. Each browser WebSocket can own one active or ringing call. The default inbound route assigns a call to an idle authenticated browser. The gateway rejects additional calls when all media slots are in use.

```text
sip_gateway SIP_IPV4 SIP_PORT TRUNK_IPV4 TRUNK_PORT RTP_PORT DID DIAL_NUMBER WEB_HOST WEB_PORT ORIGIN [CERT KEY]
```

`RTP_PORT` is the first media port. With video disabled, each configured call reserves two consecutive ports for audio RTP and RTCP. With video enabled, each reserves four consecutive ports, with video RTP and RTCP after audio. A value of zero selects the ports at startup. For two calls starting at 40000, allow UDP 40000 through 40003 in audio-only mode or 40000 through 40007 in video mode. The following command uses a PBX on UDP 5060 and an application at `http://localhost:8000`.

```sh
sip_gateway 127.0.0.1 5070 127.0.0.1 5060 40000 1001 1002 127.0.0.1 8080 http://localhost:8000
```

## Route incoming calls to VoiceXML and a browser agent

The optional desk route handles all admitted calls to this gateway's DID. It uses the same
support menu, queue and signed agents (`remote/call-center/README.md#hand-a-customer-to-an-agent`)
as web customers. Keep the normal trunk, WebSocket origin and operator token settings.
Outgoing browser calls still use the direct route and share the call capacity.

Build the gateway and services with the existing `rtc-xml` preset for WAV prompts or
`rtc-xml-linnet` for live English speech. Configure the managed room and assign its
SFU before accepting calls. For a single-slot loopback trial use the following environment.
Supply the bearer token through your process supervisor. Keep the issuer key on the server.

| Variable | Example or source |
| --- | --- |
| `TURBOMEDIA_SIP_GATEWAY_DESK_CONTROL` | `http://127.0.0.1:17933` for RoomService |
| `TURBOMEDIA_SIP_GATEWAY_DESK_SFU` | `http://127.0.0.1:17932` for the assigned SFU |
| `TURBOMEDIA_SIP_GATEWAY_DESK_ROOM` | `room-42`, matching the managed room |
| `TURBOMEDIA_SIP_GATEWAY_DESK_ID_1` | `call-42`, a reusable gateway slot, distinct from all web accounts |
| `TURBOMEDIA_SIP_GATEWAY_DESK_TOKEN_1` | Signed `room.call.control` token for this room and participant, audience `turbomedia-room-control` |
| `TURBOMEDIA_SIP_GATEWAY_DESK_CALLER_LOOKUP` | Optional `0` (default) or `1`. Enabling requires the extra `room.call.sip` scope on every slot token and a configured RoomService customer directory |

Use HTTPS outside loopback. Each additional configured slot needs its own distinct
`DESK_ID_N` and `DESK_TOKEN_N` under the same prefix. Slots are numbered from one.
Include these IDs and the web customer IDs in the Worker and RoomService worker
`call_scope` lists, for example `call-42,web-42`. Reserve separate IDs for each gateway
process. Tokens are borrowed until shutdown. Arrange rotation before expiry by draining
and restarting the process. RoomService authorizes every command. Incomplete configuration
fails startup and failed admission ends the incoming call without assigning a direct browser.

Drain desk calls before upgrading or rolling back RoomService, the gateway and the
browser page together. Every desk leg retains both `participant.call_generation`
and `participant.interaction_id` from the join response for all subsequent commands,
including hangup. This applies even when caller lookup is disabled.

For example, with a PBX sourcing UDP from port 5060 on loopback, run
`sip_gateway 127.0.0.1 5070 127.0.0.1 5060 40000 1001 1002 127.0.0.1 8081 http://127.0.0.1:8080`.
Use the Voice desk page for the agent. Dial 1001, wait for the menu and send
`telephone-event/8000` digit 1. The agent can accept or decline. Digit 2 ends the menu.
The desk path supports audio only. Either end can hang up. A slot stays occupied until
its SIP dialog and local media are released. Control errors are reported without tokens.

Rebuild callers that construct `gateway_config` and zero-initialize the new `desk` field.
To return to direct inbound routing, drain calls and remove **all** desk variables.
Run `turbo_media_test_sip_gateway` and `test_ivr_whip_transport` through Slate.
The latter exercises a real loopback SIP dialog, menu audio, DTMF, agent audio and BYE.

### Optional caller matching

Drain calls before enabling customer records (`remote/call-center/README.md#customer-records`).
Deploy matching gateway and RoomService builds together. Give each gateway token
`room.call.control room.call.sip` and set `TURBOMEDIA_SIP_GATEWAY_DESK_CALLER_LOOKUP=1`.
The gateway copies only a supported number from the initial INVITE and submits it in
`sip_caller` on the authenticated join. An empty string denotes an anonymous call.
Numbers use one to fifteen ASCII digits with an optional leading plus. No display name,
raw SIP headers or signing key are needed. The number is a hint for the assigned
agent. Verify the caller separately before disclosing account information.

Do not run legacy gateway slots against a directory-enabled room. Joins without
SIP metadata use RTC participant matching. To disable lookup, drain calls, remove
the paired RoomService paths and gateway lookup flag and restore control-only tokens.
Existing records remain on disk.

## Browser signaling

Connect to `/call` and send the token as the first text message. Wait for `{"type":"ready"}` before sending commands. Subsequent text messages are JSON. Send one command at a time and wait for `accepted` or `error` before the next one. The gateway gives HTTP headers and bodies five seconds each. Connections with no inbound data time out after five seconds. Authorized WebSockets receive a PING every two seconds, so a client that answers with PONG can stay connected between commands.

| Browser message | Behavior |
| --- | --- |
| `{"type":"dial","number":"1002","sdp":"…"}` | Uses a new offer and returns the allocated `call_id`. |
| `{"type":"accept","call_id":1,"sdp":"…"}` | Accepts an `incoming` event with a new offer. |
| `{"type":"hangup","call_id":1}` | Declines an incoming call, cancels a dial, or hangs up an established call. |
| `{"type":"dtmf","call_id":1,"digit":"#"}` | Sends one digit on the negotiated SIP `telephone-event/8000` payload. The call must be connected. |

After creating the offer with `RTCPeerConnection`, set it as the local description and wait for ICE gathering to complete before sending the SDP. Apply the `answer` event with `setRemoteDescription({type: "answer", sdp: event.sdp})`. Call state comes through `incoming`, `ringing`, `connected`, and `ended` events, with `call_id` and a SIP `code` when available. Each WebSocket receives events and issues commands for its own call. Closing it ends that call, and a connected browser can dial again after `ended`.

An `incoming` event may include `"caller":{"number":"+12025550123","name":"Reception"}` before the browser answers. Each field is optional. A restricted identity is represented as `"caller":{"private":true}`. The authenticated SIP/TLS trunk may supply an asserted identity. The gateway uses the SIP From identity when an asserted identity is unavailable or the transport is UDP. Render these fields as display text. On an analog line, the connected PBX or ATA decodes FSK and supplies the corresponding SIP identity. [SIP asserted identity](https://www.rfc-editor.org/rfc/rfc3325.html) · [ETSI on-hook data transmission](https://www.etsi.org/deliver/etsi_EN/300600_300699/30065901/01.03.01_60/en_30065901v010301p.pdf)

DTMF supports `0–9`, `*`, `#`, and `A–D` within the event range advertised by the trunk. The gateway admits one outgoing digit at a time. It sends a 100 ms event, repeats its final RTP packet twice, and returns an error for another digit during that event or its gap. The SIP leg pauses outgoing speech packets during the event. Trunk digits produce one `{"type":"dtmf","call_id":1,"digit":"#"}` event per completed digit. [RFC 4733](https://www.rfc-editor.org/rfc/rfc4733.html)

## SIP/TLS trunk

Set the following variables together to enable standard TLS with mutual authentication on the SIP trunk. The command-line SIP ports become the gateway TLS listener and PBX TLS destination ports. The browser WSS credentials are configured independently.

| Environment variable | Value |
| --- | --- |
| `TURBOMEDIA_SIP_GATEWAY_TRUNK_TLS_CERT` | Gateway PEM chain with a leaf suitable for client and server authentication |
| `TURBOMEDIA_SIP_GATEWAY_TRUNK_TLS_KEY` | Matching PEM private key, using unencrypted PKCS#8 for the tested P-256 credentials |
| `TURBOMEDIA_SIP_GATEWAY_TRUNK_TLS_CA` | PEM trust anchors for the PBX chain |
| `TURBOMEDIA_SIP_GATEWAY_TRUNK_TLS_PEER_NAME` | Expected SIP server certificate name, also used for SNI |
| `TURBOMEDIA_SIP_GATEWAY_TRUNK_TLS_PEER_SHA256` | SHA-256 digest of the PBX leaf certificate in DER form, 64 hexadecimal digits without separators |
| `TURBOMEDIA_SIP_GATEWAY_TRUNK_TLS_VERSION` | Optional exact protocol version of `1.2` or `1.3`. An unset value uses the SDK's standard TLS range |

Both connection directions verify the PBX certificate chain and leaf fingerprint. The outbound connection also verifies the configured name. The listener checks the client source IP against the configured PBX address before starting TLS. The gateway accepts SIP messages of up to 4096 bytes and sends replies on the connection that admitted the request. If the outbound connection closes, the gateway retries connection establishment. A browser dial before the replacement connection is verified returns a retryable error. [SIP transport framing and responses](https://www.rfc-editor.org/rfc/rfc3261.html#section-18)

Set `TURBOMEDIA_SIP_GATEWAY_TRUNK_SRTP=sdes` with the authenticated TLS settings to require `RTP/SAVP` with `AES_CM_128_HMAC_SHA1_80` on each accepted audio and video stream. The gateway protects RTP and RTCP on separate UDP ports. This profile accepts one inline key per direction and media stream, with the suite's default key lifetime. Peers must omit MKI and additional SDES parameters. Offers without a compatible secure audio stream receive SIP 488. A mismatched answer ends the call before media activation. An unset SRTP variable selects the private-network RTP/AVP profile. [RFC 4568 offer and answer](https://www.rfc-editor.org/rfc/rfc4568.html#section-5.1)

## FreeSWITCH trunk

Use a dedicated Sofia profile that advertises the same IP for SIP and RTP. Route each gateway DID directly to its listening address. This lab route uses a profile named `turbo_lab` and a gateway listening on UDP 5070.

```xml
<extension name="turbomedia-1001">
  <condition field="destination_number" expression="^1001$">
    <action application="export" data="rtcp_mux=false"/>
    <action application="set" data="hangup_after_bridge=true"/>
    <action application="bridge" data="sofia/turbo_lab/1001@127.0.0.1:5070"/>
  </condition>
</extension>
```

Set the profile's inbound and outbound codec preferences to the gateway's G.711 codec. Enable `dtmf-type=rfc2833` for RTP telephone events. For video, include `H264` in both codec lists and verify that `show codecs` lists H.264 from `mod_av`. The Windows 1.11.0 package extracted in the lab needed the signed Cisco OpenH264 runtime as `openh264.dll` before `mod_av` registered the codec. The dialplan exports `rtcp_mux=false` to offer separate RTP and RTCP ports to the gateway. [FreeSWITCH Sofia profiles](https://developer.signalwire.com/freeswitch/users-and-endpoints/sip-profiles/) · [FreeSWITCH channel variables](https://developer.signalwire.com/freeswitch/reference/channel-variables/) · [Cisco OpenH264 releases](https://github.com/cisco/openh264/releases)

For SIP/TLS, enable Sofia TLS on the profile and configure `tls-sip-port`, `tls-cert-dir`, and `tls-verify-policy=all`. Put the profile's certificate and key in `agent.pem` and the CA trust anchors in `cafile.pem`. On the route to the gateway, use a destination like `sofia/turbo_lab/sips:1001@127.0.0.1:5071` with the gateway's TLS port. A Salts Crypto build with the GmSSL session ticket capacity fix passed FreeSWITCH 1.11.0 mutual TLS 1.3 in both dial directions. It also negotiated TLS 1.3 with the gateway version variable unset. With an older SDK that closes the connection after receiving the PBX's session ticket, set `TURBOMEDIA_SIP_GATEWAY_TRUNK_TLS_VERSION=1.2`. [FreeSWITCH Sofia TLS configuration](https://developer.signalwire.com/freeswitch/users-and-endpoints/sip-profiles/)

For SRTP, export `rtp_secure_media` before `bridge` on each gateway route. Use `rtcp_mux=false` and leave `rtp_secure_media_mki` disabled. Disable SIP tracing on the SDES trunk because SDP contains the media keys. [FreeSWITCH channel variables](https://developer.signalwire.com/freeswitch/reference/channel-variables/) · [FreeSWITCH SDES key formatting](https://github.com/signalwire/freeswitch/blob/v1.11.0/src/switch_core_media.c#L1014)

```xml
<action application="export" data="rtp_secure_media=mandatory:AES_CM_128_HMAC_SHA1_80"/>
```

## Interoperability verification

Windows tests exercise two concurrent calls with distinct tones, cancel one of two pending INVITEs, reject an unknown DID and verify that audio and DTMF survive when another browser disconnects. They cover 60 ms Opus input framed as 20 ms PCMU, two-way audio and DTMF on a PCMA trunk, and SIP 488 when the trunk shares only `telephone-event`.

An independent local SIP peer answered a PCMA call using the static payload type in SDP. It verified the gateway's RTP payload type, 160-byte frame size, and 160-tick advance between consecutive packets. Chrome 158 received audible Opus over direct WSS signaling and DTLS-SRTP. Local Chrome tests also exercised two-way audio, DTMF and BYE with both ICE legs relayed through a local UDP TURN service. [Pion TURN](https://github.com/pion/turn/tree/v4.1.4)

Windows video tests cover bidirectional H.264 payload mapping, simultaneous audio, fragment gaps, RTP sequence wrap, queued IDR retention, and call teardown when a SIP answer declines video. In the loopback FreeSWITCH 1.11.0 lab, two gateways used Sofia's normal media mode with separate RTP and RTCP ports. Chrome 158 calls passed with PCMU in both dial directions and with PCMA in the reverse direction. Each video call decoded at least 100 frames of the other peer's 320×240 H.264 video on both sides. The video calls and a PCMA audio-only call verified Opus on both browser legs, DTMF in both directions, and release of both FreeSWITCH channels after hangup. Public-network acceptance remains pending. [FreeSWITCH 1.11.0 release](https://github.com/signalwire/freeswitch/releases/tag/v1.11.0)

On Ubuntu 24.04 x86-64, Slate built and installed the gateway and passed 55 cases across the SIP client, SIP transactions, SDP, SRTP, and gateway suites. The gateway suite covered bidirectional H.264. The loopback FreeSWITCH 1.11.3 and Chrome 158 audio test used mutual TLS 1.2 and mandatory SDES-SRTP with PCMU. Both browsers received Opus and DTMF, and both SIP channels were released after hangup. The FreeSWITCH container used in this run provided audio codecs. [Linux FreeSWITCH container](https://github.com/somleng/somleng-switch/pkgs/container/freeswitch)
