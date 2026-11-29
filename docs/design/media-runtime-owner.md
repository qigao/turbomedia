# MediaRuntime — explicit owner and source generations

Tracks #281. This is a deliberate source/API/ABI cutover, not a compatibility migration.

## R0: session contract

- Runtime owns one registry. Explicit capacity configuration; no default zero-size configuration for a server runtime.
- Publisher open creates a detached source, registers its complete explicit track set, and inserts once. A second publisher on the same key is rejected. A failed track admission leaves no registry entry and no published statistics.
- One publisher owns one source generation; close consumes the session and removes the source and subscriptions. Retaining an orphan source after publisher close is not supported. Retained recordings, if needed, are separate objects rather than a compatibility mode.
- Player opens against the exact generation from the value-only description. RTSP DESCRIBE/PLAY must refer to that generation. RTMP play selects the current source on the serialized owner in its one request. Closing an old player never unsubscribes a replacement.
- No public runtime get-or-create, borrowed source lookup, direct key-only publish/remove/subscribe methods, empty Server facade, count-only fabricated RTSP track API, or retained legacy aliases. Frame callbacks receive a borrowed frame, not a mutable registry source. The standalone source/registry API remains the actual source implementation, not a bridge to an old Runtime.
- RTSP uses declared SDP tracks and exact control URI, not fabricated encoding names/track identities or a single-track URI fallback. Value metadata contains no borrowed codec private-data pointer.

## In-tree caller migration

- WebRTC collects the negotiated track set from the backend's synchronous offer processing before creating the publisher. WHEP describes a generation before negotiating send tracks and binds that same generation after connection. Unsubscribe before releasing the protocol backend.
- Pipeline is a first-class Runtime protocol participant. The input is a generation-bound Player; its output is a Publisher admitted with the complete derived track set. Both are closed during pipeline destruction or failed preparation. The output must not survive its owning pipeline as an orphan. The existing bounded input packet queue and callback backpressure contract remain.
- Metadata contains the codec-private byte count, never a borrowed pointer. Copy-only pipelines copy the bytes into their own storage through a generation-checked, bounded copy operation. Transcode output still has no inherited private bytes.
- Existing pipeline and WebRTC fixtures use explicit capacities, real session admission, publish/subscribe and value metadata rather than direct source mutation.

## R1 — dedicated media owner and protocol queue admission

- One dedicated runtime thread owns registry mutations and all source reads. Every public describe, private-byte copy, open, publish and close enters a typed synchronous FIFO; RTMP selects the current generation inside its own open command, not from a caller-thread registry lookup. No parallel caller-side implementation.
- Command capacity and maximum frame/private-track bytes are explicit nonzero runtime configuration. A queued command borrows caller data until completion, so no additional unbounded command payload allocation. The pending FIFO is bounded, plus one active command. Publish fails ERR_FULL if admission is full; control operations wait for a slot, and close waits until settlement. There is no retry/replay of rejected commands.
- Session handles have one caller owner. Closing a session waits for its enqueue endpoint to quiesce before freeing the protocol context; the runtime is destroyed only after sessions are closed and all callers/observers joined. The worker drains accepted commands and destroys the registry before join returns. Stats remain a coherent independent snapshot.
- The player configuration uses an explicit enqueue endpoint (not an arbitrary network callback). It may copy/admit a packet into a bounded protocol queue and return admission status. It must not wait on the protocol owner or reenter runtime commands. The media owner holds no command mutex while admitting a frame.
- RTSP native TCP/KCP uses the existing bounded generation-tagged send command queue; WebSocket uses the released CHttp command submission path. Pipeline uses its existing bounded packet input ring. WebRTC owns a bounded RTP delivery queue: one copied packet admission, then actual send on the player's pump, with count and byte budgets. The old unused backend event-capacity settings are removed. WebRTC send failure is reported by the player pump, not retroactively by a publisher that already admitted a packet. Queue overflow is explicit ERR_FULL at the endpoint; R2b.1 isolates that failure from the publisher and cancels remaining unsent WebRTC packets.
- The previous protocol-specific transport implementations remain single, not compatibility paths. The source's standalone synchronous callback API is the source implementation; runtime endpoints obey the stricter queue admission contract.

R1 validation exercises two independent RTMP/RTSP producer threads repeatedly opening, publishing and closing distinct source generations while a stats observer reads snapshots; a controlled stalled test endpoint proves a saturated FIFO does not execute the rejected command. Existing source, RTSP, Pipeline and WebRTC tests remain in the native matrix. WebRTC tests prove copied payload lifetime, explicit byte/count saturation, send-on-pump and terminal send failure. The full-source TSan gate must run the concurrent Runtime tests.

## R1 acceptance — 2026-11-29

PR #285 merged after exact HEAD `1a3032e5` passed Native Platform #668 (7/7), RTSP kernel #152 (6/6), ASan/UBSan #163 and full-source TSan #190. The public Session API is now executed on the dedicated media owner.

## R2a — independent real RTSP network owners

The existing RTSP adapter executable now contains a dual-listener TCP case. Two actual server workers share one Runtime; each listener plays the other's publisher. Both publishers submit packets before the controller reads either player. Verify exact payloads on both connections, publisher teardown and same-key replacement, protocol 404 for stale DESCRIBE/SETUP generation, closure of an old active player after a replacement subscriber opens, continued playback of the unrelated source, and exact final source/track/subscription counts. Keep the existing single-listener multi-track and UUID checks. The test belongs to the existing native platform, RTSP ASan/UBSan and full-source TSan jobs, with no additional workflow. Remove the disabled-feature empty test because the target is already gated by CMake.

This qualifies real independent RTSP owners, not simultaneous RTSP/RTMP/WebRTC wire traffic. The low-level RTMP server parser and Runtime RTMP session entry points still need a concrete network-owner adapter; the current RTMP streamer is a client. Do not claim RTMP wire integration from protocol-tagged Runtime calls.

## R2a acceptance

PR #286 merged at `8ec23f07`; exact HEAD `2e53ad6a` passed native platform #670 (7/7), RTSP kernel #154, ASan/UBSan #165 and source TSan #192. Master #671 subsequently failed an unrelated monitor recovery-preview predicate; #287 tracks that repair.

## R2b.1 — independent delivery settlement

Replace the Source callback pair and Runtime enqueue fields with one required typed delivery endpoint (enqueue, failed, context). Source admission failure returns to the publisher. After successful admission, each live subscriber gets one enqueue attempt. An enqueue failure removes that subscription before notifying its endpoint with the original error exactly once. Fanout continues to all other subscribers, and successful publication cannot be retried as a whole. Source and Runtime count failed subscriptions separately from total removals. A retired player's caller-owned handle remains valid until close; close cannot double-count removal or touch a new subscriber. Replay failure before admission returns directly to the opening caller, not a live failure callback.

WebRTC cancels pending RTP on the first terminal delivery error and reports it from its own pump, which closes its player handle. Local network send failure also closes that handle without returning a retroactive publisher error. Pipeline translates endpoint failure to its own run result and wakes its runner. RTSP stores the error in its binding and reports it through session GET_PARAMETER; TEARDOWN remains legal. This does not yet force transport closure or cancel already admitted RTSP transport packets. That is a separate R2b.2 gate; do not describe a retired RTSP subscription as a closed socket.

Native acceptance extends existing Source/Runtime, RTSP, WebRTC and Pipeline tests. An actual RTSP player rejects a frame above the 16-bit interleaved wire limit, a subsequent in-process endpoint receives that frame, and a fresh RTSP player receives the next representable packet. Pipeline and WebRTC tests exercise real bounded queue overflow. Deterministic saturation of an actual RTSP transport queue is still R2b.2. Failed and healthy subscription counts settle exactly. No new workflow or compatibility API.

## R2b.1 acceptance

PR #288 merged at `53b7eb0d`; exact HEAD `9b1f3494` passed native platform #675 (7/7), RTSP kernel #157 (6/6), ASan/UBSan #168 and source TSan #195.

## R2b.2a — native RTSP queue isolation

Replace the shared head-of-line FIFO with one fixed aggregate slot pool and one FIFO per active TCP/KCP session. Admission enforces both aggregate and per-peer byte/record limits before retained allocation. Default peer quota is half of aggregate for multi-connection listeners (at least one record and one maximum-sized record in bytes); a single-connection listener uses the aggregate. The connection owns its FIFO, and owner-side release returns all local slots before reuse. The worker visits peers once per rotating sweep, leaves a busy peer's head queued, advances other peers, and drives native progress between sweeps. Remove recursive drain from send callbacks. Native admission returns Salts status rather than collapsing all errors to -1. The media adapter maps capacity/size rejection to ERR_FULL (RTSP 453 on session GET_PARAMETER), allocation failure to ERR_NOMEM, invalid input to ERR_INVALID and terminal/state failure to ERR_STATE.

Existing real TCP tests fill one peer's record quota and then its byte quota within a live owner callback, verify another peer accepts and receives data in both cases, and prove FIFO and slot reuse without fake transport or sleeps. This validates local queue admission and FIFO behavior, not deterministic kernel-level EBUSY on a slow peer or complete cancellation of already admitted transport records. Existing actual TCP, KCP, WebSocket, RTSP adapter and sanitizer gates remain.

## R2b.2b.1 — generation-bound RTSP terminal admission

Capture a value identity (server lifetime, one-based slot, generation) in a live RTSP owner callback. The borrowed pointer does not survive retirement. Abort validates the exact live identity under the admission mutex and seals new copied records. TCP/KCP use one terminal intent embedded in the session, not a payload command. The native owner claims the intent, returns pending FIFO records to the shared pool, and dispatches CNet CLOSE or packet-session close outside the mutex. A record already claimed by the owner is allowed to settle at the transport; the aborting caller never frees that record. WebSocket uses the canonical CHttp abort admission, not a second queue. Duplicate, stale, and stop return explicit Salts errors. Ordinary TEARDOWN and graceful protocol replies remain distinct.

Extend the existing real TCP per-peer queue case: fill the failed peer's FIFO in the owner callback, abort while saturated, reject duplicate and later sends, verify the healthy peer's packet and response, observe actual close before reusing the only free slot, reject the old generation and verify the replacement packet. No extra CI workflow, executable, or fake transport. This is the transport primitive gate, not yet MediaRuntime delivery-failure wiring or deterministic native kernel EBUSY qualification.

## R2b.2b.2 — terminate failed MediaRuntime delivery

RTSP captures its session identity when creating the adapter binding. The live delivery-failure callback now submits that identity to the canonical abort API; it does not wait on the protocol owner or call Runtime close recursively. Runtime has already settled the failed subscription before notification. The RTSP owner retires the binding and closes its caller-owned protocol-session handle only after terminal dispatch. Source failure statistics are not incremented twice. Remove the historical GET_PARAMETER failure-status storage and reporting. A normal RTSP request or TEARDOWN remains distinct.

For a failed synchronous PLAY replay, distinguish zero admitted records from partial admission. A failure before any admitted record retains the ordinary RTSP error response (including stale source-generation rejection). If replay admitted records before rejecting a later one, seal and abort that session so pending records cannot escape after failed PLAY. Replay rejection is not a live subscription failure and does not increment Runtime subscription counters. Binding memory stays valid until the synchronous open/close command settles. The media owner records successful delivery; the RTSP owner reads that flag only after unsuccessful synchronous admission with no remaining live subscription.

Extend the existing real TCP adapter delivery-failure case with a single native session slot. An oversized frame retires only the failed RTSP peer; an independent endpoint still receives it, and another RTSP peer can open without closing the old client. A cached keyframe followed by an oversized frame fails partial PLAY, discards admitted FIFO records, and permits slot reuse with a fresh GOP. Verify exact live subscription counters, no stale delivery and healthy endpoint continuity. Existing native and source TSan workflows remain unchanged.

## R2b.2b.3 — cross-transport terminal qualification

Reuse the existing real peer identity/FIFO case for authenticated KCP, including record and byte saturation, duplicate abort, rejection after sealing, healthy peer traffic, terminal callback, and generation reuse. A closed KCP server session is a local terminal, not proof that an old client immediately observes EOF. Keep the old client alive through replacement admission and verify no cancelled record is delivered in its bounded receive. Reuse the same identity/retirement case over real CHttp WebSocket connections. The CHttp worker and network owner are separate; the WebSocket case does not assume a saturated queue or that already accepted transport work can be recalled. The healthy peer completes another actual request after terminal notification before opening the replacement. Upstream CHttp #314 supplies reserved command-queue abort evidence; native RTSP kernel pressure is still a distinct gate. No new workflow, executable, fake transport, sleeps, or production compatibility path.

## R2b.2b.4a — native retained-send admission isolation

The local FIFO alone did not bound a slow TCP peer's share of CNet's shared retained-write credits. Configure CNet's actual hard send limit to two operations per peer and twice the connection capacity in aggregate. The RTSP owner visits each peer with a bounded three-attempt budget, stops that visit on the first native BUSY/FULL, rotates fairly, and polls before another visit. KCP retains its one-record visit. Store one immutable pool buffer per accepted FIFO record and submit that exact buffer to CNet; no second allocation/copy on submission or repeated backpressure. CNet owns its own retain until native settlement; local cancellation only releases FIFO-owned records.

Expose live generation-bound native send stats (pending records/bytes and actual ENOBUFS/EBUSY admission counts); WS remains CHttp-owned. Extend the existing real peer test to submit three small records before owner progress. The third native admission hits the real two-operation CNet limit, while another peer still progresses; all three records subsequently arrive in order. Check actual native FULL count, empty FIFO, saturated local abort, and stale-generation rejection. This qualifies bounded native admission pressure, not kernel socket saturation or cancellation while a kernel write is definitely outstanding. No new workflow or executable.

## Remaining R2/R3 gates

- R2b.2b: generation-bound terminal transport control independent of ordinary send capacity, cancellation of pending media records on subscription failure, partial replay cleanup, and deterministic actual transport saturation qualification. Upstream SaltsCNet 0.1.24 now reserves generation-bound CLOSE admission (qigao/salts-cnet#313), and CHttp 0.1.9 exports generation-bound abnormal WebSocket abort (qigao/chttp#314). CHttp #316 remains an open intermittent GOAWAY diagnostic issue. First qualify the complete matched released SDK family including SaltsNetUtils 0.1.2. The RTSP adapter now wires live delivery failure and partial replay to terminal admission; exact-head native and TSan qualification remain required. Deterministic native kernel backpressure and dedicated KCP/WS abort scenarios are separate remaining gates. Do not retry/fallback around upstream admission. WebSocket admission remains in its canonical CHttp owner, not a second RTSP transport queue.
- Actual heterogeneous protocol network owners and end-to-end packet/codec ownership.
- Source-end notification, bounded shutdown/cancel settlement across all protocol delivery queues, including stale pending-packet disposal and full source sanitizer evidence. Extend existing native integration tests rather than create probes.
- Measure media throughput/latency and memory with real multi-source traffic; do not equate correct synchronous admission with an optimized zero-copy data plane.

Acceptance: existing source and server Runtime CTests exercise explicit insertion, duplicate source rejection, complete-track transaction, metadata capacity, cached replay, stale generation and publisher-first close, real protocol payloads, and concurrent stats observers. The RTSP adapter and monitoring integration continue using the same production Runtime. Require full native platform CI and current RTSP ASan/UBSan and source TSan. No new probe, consumer or installer suite. R1 acceptance is distinct from full multi-protocol network qualification.
