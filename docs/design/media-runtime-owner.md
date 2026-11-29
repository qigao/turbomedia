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
- RTSP native TCP/KCP uses the existing bounded generation-tagged send command queue; WebSocket uses the released CHttp command submission path. Pipeline uses its existing bounded packet input ring. WebRTC owns a bounded RTP delivery queue: one copied packet admission, then actual send on the player's pump, with count and byte budgets. The old unused backend event-capacity settings are removed. WebRTC send failure is reported by the player pump, not retroactively by a publisher that already admitted a packet. Queue overflow is explicit ERR_FULL; close cancels remaining unsent packets.
- The previous protocol-specific transport implementations remain single, not compatibility paths. The source's standalone synchronous callback API is the source implementation; runtime endpoints obey the stricter queue admission contract.

R1 validation exercises two independent RTMP/RTSP producer threads repeatedly opening, publishing and closing distinct source generations while a stats observer reads snapshots; a controlled stalled test endpoint proves a saturated FIFO does not execute the rejected command. Existing source, RTSP, Pipeline and WebRTC tests remain in the native matrix. WebRTC tests prove copied payload lifetime, explicit byte/count saturation, send-on-pump and terminal send failure. The full-source TSan gate must run the concurrent Runtime tests.

## R1 acceptance — 2026-11-29

PR #285 merged after exact HEAD `1a3032e5` passed Native Platform #668 (7/7), RTSP kernel #152 (6/6), ASan/UBSan #163 and full-source TSan #190. The public Session API is now executed on the dedicated media owner.

## R2a — independent real RTSP network owners

The existing RTSP adapter executable now contains a dual-listener TCP case. Two actual server workers share one Runtime; each listener plays the other's publisher. Both publishers submit packets before the controller reads either player. Verify exact payloads on both connections, publisher teardown and same-key replacement, protocol 404 for stale DESCRIBE/SETUP generation, closure of an old active player after a replacement subscriber opens, continued playback of the unrelated source, and exact final source/track/subscription counts. Keep the existing single-listener multi-track and UUID checks. The test belongs to the existing native platform, RTSP ASan/UBSan and full-source TSan jobs, with no additional workflow. Remove the disabled-feature empty test because the target is already gated by CMake.

This qualifies real independent RTSP owners, not simultaneous RTSP/RTMP/WebRTC wire traffic. The low-level RTMP server parser and Runtime RTMP session entry points still need a concrete network-owner adapter; the current RTMP streamer is a client. Do not claim RTMP wire integration from protocol-tagged Runtime calls.

## Remaining R2/R3 gates

- Actual heterogeneous protocol network owners and end-to-end packet/codec ownership. Slow-player isolation needs an explicit result contract: today a failed enqueue in `turbo_media_source_publish` stops fanout and may terminate the publisher, even after earlier subscribers accepted a frame. Design independent subscriber settlement rather than silently swallowing an error or retrying a partially delivered frame.
- Bounded shutdown/cancel settlement across all protocol delivery queues, including stale pending-packet disposal and full source sanitizer evidence. Extend existing native integration tests rather than create probes.
- Measure media throughput/latency and memory with real multi-source traffic; do not equate correct synchronous admission with an optimized zero-copy data plane.

Acceptance: existing source and server Runtime CTests exercise explicit insertion, duplicate source rejection, complete-track transaction, metadata capacity, cached replay, stale generation and publisher-first close, real protocol payloads, and concurrent stats observers. The RTSP adapter and monitoring integration continue using the same production Runtime. Require full native platform CI and current RTSP ASan/UBSan and source TSan. No new probe, consumer or installer suite. R1 acceptance is distinct from full multi-protocol network qualification.
