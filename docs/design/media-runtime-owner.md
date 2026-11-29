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

## Owner contract and next gate (R1)

R0 requires the caller to serialize session admission, descriptions, publish and close on one owner; only statistics may be read concurrently. Callbacks must not reenter mutation, and frame data is borrowed for the callback duration. All session handles must be closed and observers joined before runtime destruction. R0 is not a concurrent dispatcher implementation.

R1 replaces that caller-side serialization with one explicit Runtime Owner and bounded typed command admission. Protocol owners submit session creation, frame publish and close to the media owner; no second implementation or forwarding compatibility API. Player delivery must use bounded per-protocol queues, not cross-owner synchronous callbacks. Preserve generation identity, explicit backpressure, exactly-once accepted-command settlement, teardown and callback lifetime. Migrate actual RTSP and RTMP users together and retain native/sanitizer tests.

Acceptance: existing source and server Runtime CTests exercise explicit insertion, duplicate source rejection, complete-track transaction, metadata capacity, cached replay, stale generation and publisher-first close, real protocol payloads, and concurrent stats observers. The RTSP adapter and monitoring integration continue using the same production Runtime. Require full native platform CI and current RTSP ASan/UBSan and source TSan. No new probe, consumer or installer suite; no claim of R1 concurrency until its own real multi-owner tests pass.
