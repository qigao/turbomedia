# TurboMedia StreamGraph v2 — unified media execution architecture

**Status.** The desktop adapter compiles StreamGraph v2 YAML and uses CFlow for FFmpeg and Runtime/RTP media execution. The finite MPEG-TS remux example uses the same CFlow adapter. The CPU plugin adapter resolves Source, read-only Processor and Sink factories through Salts ServiceHost. General provider negotiation remains a proposal. [Desktop media adapter](https://github.com/qigao/Orbit/blob/master/streamgraph/media/README.md) The CPU plugin adapter and finite remux app live in Orbit.

**Tracking:** [#162](https://github.com/qigao/turbomedia/issues/162) with implementation work [#163](https://github.com/qigao/turbomedia/issues/163)–[#167](https://github.com/qigao/turbomedia/issues/167).  
**Consumer:** [TurboInteract #4](https://github.com/qigao/turbo-interact/issues/4).

> The examples below describe the proposed general provider model. The desktop adapter's public header and runnable configurations document the shipped entry points. [C API](https://github.com/qigao/Orbit/blob/master/streamgraph/media/include/turbo_streamgraph_media.h) · [Runnable media graph](https://github.com/qigao/Orbit/blob/master/streamgraph/media/examples/ffmpeg_streamgraph.yml)

## 1. Why v2, and ownership

TurboMedia has protocol and media inputs, codecs, filters, HLS, RTP/RTC, capture, and playback components. The desktop adapter covers bounded FFmpeg and Runtime/RTP graphs. The general provider model extends their typed execution and ownership contracts to device and client paths.

**One media execution substrate**:
- `TurboMedia::StreamGraph` **Shared Core**, buildable headlessly where its dependencies exist, without FFmpeg, desktop `ServerRuntime`, OpenCV, Android or Turbo-Flow.
- Optional `FFmpeg`, `RuntimeRTP`, `RTC`, `Capture`, `Vision`, `Mobile` **providers** register their own capabilities; each backend depends on Core, not vice versa.
- The desktop media adapter compiles bounded profiles into a StreamGraph program and binds its track processors and sink edges to CFlow execution.
- `Turbo-Flow`, `TurboSCXML`, and `TurboInteract` are **downstream**, not dependencies of StreamGraph Core. TurboInteract owns GraphBridge and Action Owner.

### System context

```mermaid
flowchart TB
    APP["TurboInteract / Media Application"]
    PLAN["ApplicationPlan / SCXML Control"]
    APP --> PLAN

    subgraph SG["TurboMedia StreamGraph v2 Shared Core — proposed"]
        COMP["Graph compiler<br/>typed ports / capability negotiation"]
        OWNER["Media ExecutionPlan owner<br/>bounded scheduling / drain"]
        STORE["FrameStore<br/>FrameRef / Pin / FrameLease"]
        COMP --> OWNER
        OWNER --> STORE
    end

    subgraph PROVIDERS["Optional provider implementations"]
        SRC["Sources<br/>File / RTSP / RTP / RTC / Capture / Mobile"]
        PROC["Processors<br/>Demux / Decode / Filter / Vision"]
        SINK["Sinks<br/>Playback / Mux / Record / Stream"]
        SRC --> PROC --> SINK
    end

    DATA["Turbo-Flow DataGraph<br/>typed facts, not pixels"]
    CTRL["TurboSCXML<br/>lifecycle / state"]
    BRIDGE["TurboInteract GraphBridge<br/>bounded owned messages"]

    PLAN -->|"compile media subplan"| COMP
    PLAN -->|"control intent"| CTRL
    SRC --> OWNER
    OWNER --> PROC
    PROC --> STORE
    PROC -->|"ObservationEvent plus FrameRef"| BRIDGE
    BRIDGE -->|"typed events"| DATA
    DATA -->|"decision event"| CTRL
    CTRL -->|"AnalysisRequest"| BRIDGE
    BRIDGE -->|"admitted request"| OWNER
    CTRL -->|"start / stop / profile"| OWNER
    OWNER --> SINK
```

The arrows represent **logical routing**. No callback may recursively advance the foreign Graph or SCXML Session. This does not mandate threads or raw pointer transfers.

## 2. Canonical typed graph and Port negotiation

Graph definition has stable node/port/edge identities, a schema version, immutable provider constraints, explicit budgets and policy. Compile checks DAG topology, same-kind edges, schemas, declared formats and timebases, provider constraints and resource ceilings before I/O. For unknown inputs, Prepare verifies actual tracks, timebases, codec parameters and framing through bounded, cancellable probing. Graph Owner enables packet admission after required sink headers succeed. A failure reports the node, port and reason. Already-written output is an external effect.

| Port kind | Data semantics | Main contract |
| --- | --- | --- |
| `ByteStream` | Borrowed/owned byte buffers | Framing, offset, EOF, finite byte budget |
| `RTPPacket` | Encoded transport packet | SSRC/MID/track, sequence, RTP clock, session epoch |
| `EncodedPacket` | Access unit/packet | Codec config, PTS/DTS, timebase, packet ownership |
| `VideoFrame` | Decoded image surface | Dimensions, pixel format, planes, color, clock, memory domain and FrameLease |
| `AudioFrame` | Decoded audio samples | Sample format/rate/layout, sample clock, memory domain and FrameLease |
| `ObservationEvent` | Small structured inference output | Schema ID/version, frame/model identity, geometry, correlation; **no pixels** |

Mixing Port kinds is invalid unless an **explicit** node consumes and produces the relevant kinds (for example `depacketize`, `decode`, `convert`, `infer`). No anonymous `void*` blob as public Graph payload and no implicit GPU->CPU copy. Format conversion and timebase/clock adjustment must be explicit in the plan and observable.

A typed `Source` may be file/URL/RTC/camera/Android capture, but its presence in today's repo **does not automatically mean** it is a StreamGraph v2 provider. Each source is admitted only after its adapter has tests and a declared capability matrix.

An FFmpeg demux source and mux sink each own an `AVFormatContext`. The source exposes encoded tracks and the sink accepts encoded tracks, keeping protocol setup, container seeks and segment output in the provider that owns them. A separate `ByteStream` edge requires declared transport, framing, seek and EOF capabilities.

Graph Owner binds a stable track ID scoped to the source session generation. A prepared configuration owns immutable codec parameters, bounded extradata, framing and rational timebase. Packets retain their configuration generation until all accepted deliveries settle. A provider that supports reconfiguration must sequence an ordered barrier after old-generation work and reopen, segment or renegotiate affected sinks before admitting packets of the next generation. The first fixed-format profile rejects reported format changes before admitting the affected packet. Timestamp conversion uses the input and output timebases of each transform. A remux rescales separately into each muxer's final stream timebase.

## 3. Provider/Node ABI and lifecycle

All public interfaces should be C11 size/versioned, with CMeta typed Component/Interface binding **only when exact ABI and lifecycle are proven**. No new global RTTI/provider-service registry. Provider instances hold codec/model contexts and their own necessary Plugin/DSO generation lease; a caller-facing descriptor is not the owner of an instance.

```c
/* PROPOSED, not a real SDK header; names for contract review only. */
typedef struct turbo_stream_graph turbo_stream_graph;
typedef struct turbo_media_frame_store turbo_media_frame_store;
typedef struct turbo_media_frame_lease turbo_media_frame_lease;

typedef enum tm_port_kind {
    TM_PORT_BYTESTREAM, TM_PORT_RTP_PACKET, TM_PORT_ENCODED_PACKET,
    TM_PORT_VIDEO_FRAME, TM_PORT_AUDIO_FRAME, TM_PORT_OBSERVATION
} tm_port_kind;

typedef struct tm_port_descriptor_v1 {
    uint32_t size;
    uint32_t version;
    uint32_t port_kind;
    uint32_t direction;
    uint64_t schema_id;
    uint64_t capability_bits;
} tm_port_descriptor_v1;

/* Factory instances are created/bound only after immutable plan preflight.
 * prepare/commit are distinct from processing; callbacks are owner-serialized.
 * flush, quiesce, terminal settlement and destroy require declared ordering. */
```

Suggested logical lifecycle:
1. **compile:** parse and canonicalize, resolve immutable provider/port capabilities and limits; no native side effects;
2. **prepare:** create bounded provider/session/edge resources with partial-failure unwind;
3. **start/commit:** publish one owner generation; accept work only after start commit;
4. **run:** media Owner progresses bounded edges; no worker/codec callbacks under foreign locks;
5. **quiesce:** stop new ingress and new frame pins/analysis admission; accepted work remains owned;
6. **drain:** release frame/packet refs, codec flush/trailers and GPU fences; deliver terminal status;
7. **destroy:** only after all owner callbacks, pin credits and DSO generations quiesce.

Compile rejects unsupported topology and declared capabilities. Prepare rejects any unresolved or unsupported discovered format before media admission.

## 4. FrameStore as the media-data authority

FrameStore is part of TurboMedia, independent of TurboInteract. It owns finite CPU frame backing and optionally GPU surface/fence resources. Salts `mem_buffer_t` may back CPU memory internally but **does not replace** FrameStore's slot identity, pin admission, GPU synchronization or lifecycle.

- `FrameRef`: immutable identity with `store_id`, `store_generation`, `slot`, `slot_generation`, `frame_id`, `source_session_generation` and `display_generation`. Copying a FrameRef retains **nothing**.
- **Weak lookup:** use FrameRef to attempt acquire, may return `STALE_FRAME` after eviction.
- **Pin ticket:** move-owned *admission credit*, one per asynchronous interested consumer; Store retains backing after valid reservation. Commit transfers obligation; discard or terminal settlement releases it exactly once. A copied numeric ticket does not mint a new credit.
- **FrameLease:** scoped right to map/read a supported CPU/GPU memory domain; cannot outlive pin/acquisition owner. Mapping an incompatible GPU device returns unsupported or requires an **explicit** scheduled conversion node. A fence/pending GPU operation delays retirement; a timeout does not free still-borrowed storage.
- Slot reuse increments slot generation; Store reincarnation increments Store generation. Crash/reboot invalidates all in-process refs. No raw runtime-state persistence.

The installed `tm_fs_frame_ref_v1` layout is the compatibility baseline, including `display_generation`. Timestamps belong in delivery metadata. CPU producers use the copy-based publishing API. A direct FFmpeg allocator requires profiling, verified Codec layout and thread capabilities, a unique commit/abort obligation, and an independent typed decoder retain. The Store Owner must settle that retain on final FFmpeg buffer release even for allocations that never yielded a frame. Retention and the DSO lease cover pending release notifications through quiescence.

```mermaid
sequenceDiagram
    autonumber
    participant Source as StreamGraph Source
    participant Store as FrameStore
    participant Vision as Vision Node
    participant Bridge as TurboInteract GraphBridge
    participant Flow as Turbo-Flow

    Source->>Store: publish decoded frame
    Store-->>Vision: FrameRef + granted local lease
    Vision->>Vision: primary inference
    Vision->>Store: release local lease
    Vision->>Bridge: ObservationEvent plus weak FrameRef
    Bridge->>Flow: small owned typed Observation
    Flow-->>Bridge: AnalysisRequest with FrameRef
    Bridge->>Store: reserve pin for delayed consumer
    alt frame valid and capacity reserved
      Store-->>Bridge: pin ticket
      Bridge->>Bridge: prepare / commit owned request
      Bridge->>Vision: hand off request + pin obligation
      Vision->>Store: acquire FrameLease using pin
      Store-->>Vision: mapped frame or typed error
      Vision->>Vision: OCR / secondary inference
      Vision->>Store: release lease and settle pin
      Vision-->>Bridge: correlated AnalysisResult
    else stale or full
      Bridge-->>Flow: explicit rejected / stale result
    end
```

The **asynchronous request** obtains its pin *before* committing a queued request. The initial observation may carry only a weak FrameRef; if it has already expired before pin reservation, return `STALE_FRAME` and request a new observation. FrameStore does not need to understand Turbo-Flow or SCXML.

## 5. Scheduling, QoS and failure domains

**One mutable owner per codec/provider/session**. The graph may have many owner contexts, but their handoffs use finite queue/credit limits; never claim a shared async event loop without an explicit owner. Memory, queue items, frame count, retained duration, deadline and pending GPU operations are finite plan budgets.

| Edge policy | Admission and saturation | Use case |
| --- | --- | --- |
| `ordered.lossless` | Block within explicit bound / fail branch; never drop committed data | recording, archival, exact packet relay |
| `sample` | Admit configured subset before claim; count sampled frames | inference and analytics |
| `latest` | Coalesce only **unclaimed** frames; do not recycle pinned/leased backing | preview and disposable detection |

Each sink/processor branch declares whether its failure is isolated or propagates upstream, and whether downstream slowness is allowed to throttle its source. Shared decoder errors affect all dependent branches. A sink crash cannot silently truncate recorded output while reporting success. FFmpeg header/packet/trailer lifecycle remains provider-owned with exact first-error reporting; external streaming effects cannot be transactionally rolled back.

Explicit v2 policies may isolate branches. A full lossless branch can backpressure only a pausable source. If it cannot throttle, overflow settles as branch or graph failure by policy. A dropping encoded-video branch can evict its unclaimed entries and resume at a complete, independently decodable access unit with matching configuration. It must settle taken entries, signal the discontinuity to the affected sink and preserve RTP sequencing within the same SSRC.

The finite remux profile implements sink failure isolation within synchronous ordered delivery. Each branch retains its own failure and successful delivery count. An isolated sink stops taking packets after failure, while the surviving sinks receive the current packet and continue through EOS. The result reports partial completion and preserves the failed branch's error. A shared error or failure of the last surviving sink terminates execution. Independent queues and realtime overflow recovery require their own admission and scheduling contracts.

## 6. Declarative plans

The finite FFmpeg profile follows Praktor's separation of text admission, immutable topology and owner-side runtime state. The YAML front end compiles to `tm_sg_program`. The optional remux profile lowers its ordered sink group to effectful CFlow Graph nodes and drives one packet at a time. StreamGraph and the media provider own the topology constraints, packet lifetime, ordered delivery, trailers and error settlement. [Praktor runtime architecture](https://github.com/qigao/praktor#runtime-architecture) The remux configuration lives in Orbit at `apps/remux/streamgraph_remux.yml`.

The following capture and analysis graph describes the proposed general v2 format.

```yaml
api_version: turbo.media.stream/v2
graph:
  id: android-analysis
  budgets:
    max_nodes: 16
    max_edges: 24
    frame_slots: 12
    max_retained_bytes: 100663296
  nodes:
    - {id: capture, factory: android.screen_source, output: encoded}
    - {id: decode, factory: ffmpeg.decode, media: video}
    - {id: split, factory: frame.tee}
    - {id: preview, factory: frame.preview, qos: latest}
    - {id: sampler, factory: frame.sample, every_n: 3}
    - {id: detect, factory: vision.ncnn, model_id: game-ui}
    - {id: observations, factory: observation.emit}
  edges:
    - {from: capture.encoded, to: decode.in}
    - {from: decode.frame, to: split.in}
    - {from: split.preview, to: preview.in}
    - {from: split.analysis, to: sampler.in}
    - {from: sampler.frame, to: detect.in}
    - {from: detect.observation, to: observations.in}
```

Node names/factories are illustrative; `android.screen_source`, `frame.tee` and `vision.ncnn` **are not presently exported factories**. Build/load the provider only when selected platform and installed dependencies support it.

## 7. Migration, platform matrix and external consumers

The StreamGraph Core is platform-neutral. Linux and Windows select the desktop media adapter with FFmpeg I/O and ServerRuntime. Android and iOS source providers depend on Core and the capabilities available on those platforms.

Migration dependencies:

| Workstream | Parent | Owner / result |
| --- | --- | --- |
| [M0 typed graph #163](https://github.com/qigao/turbomedia/issues/163) | none | shared core C11 descriptor/graph |
| [M1 FrameStore #164](https://github.com/qigao/turbomedia/issues/164) | M0 for final ABI | credits, leases and ABA |
| [M2 runtime #165](https://github.com/qigao/turbomedia/issues/165) | M0+M1 | bounded owner scheduling/QoS |
| [M3 providers #166](https://github.com/qigao/turbomedia/issues/166) | M0+M2 | FFmpeg/RTP/Capture migration |
| [M4 vision #167](https://github.com/qigao/turbomedia/issues/167) | M1+M2+M3 | typed observation and analysis request |
| [#46](https://github.com/qigao/turbomedia/issues/46), [#47](https://github.com/qigao/turbomedia/issues/47), [#48](https://github.com/qigao/turbomedia/issues/48), [#49](https://github.com/qigao/turbomedia/issues/49) | existing | deepening RTP, DAG, output variants, reconfiguration |
| [TurboInteract #4](https://github.com/qigao/turbo-interact/issues/4) | upstream SDK | installed consumer conformance |

For v1 lowering, preserve configured sink order, shared backpressure, successful delivery counts, the first failing output and the observable output prefixes. Preserve v1 stop and trailer behavior. Keep the existing v1 entry point until each migrated topology passes parity. Select the candidate explicitly during validation and record a version rollback path. Once a topology cuts over, the canonical plan executes it and returns its own errors. Introduce independently queued branches through explicit v2 configuration.

## 8. What “design complete” means

This document is a **review candidate**, not a frozen interface. Design freeze requires:
1. Typed Port matrix and concrete provider ABI layout signed off by TurboMedia/RTC/Android consumers.
2. FrameStore/Pin/Lease ownership with stop, GPU fences and process-boundary limitations demonstrated by executable fake-store interleavings.
3. Executor owner topology / credit handoff contract and per-branch QoS/error-drain semantics reviewed.
4. Versioned configuration with exact preflight error diagnostics and cross-platform capability matrix confirmed.
5. Slate package/component and FFmpeg migration steps validated through independent SDK consumers. Optional desktop dependencies stay in their providers.
6. Mermaid architecture + lifecycle and negative-tests review accepted, then public ABI code may proceed.

Review this document with [ownership/conformance ledger](streamgraph-v2-ownership-conformance.md); it defines exact failure gates and open decisions.
