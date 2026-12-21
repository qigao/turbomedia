# TurboMedia IVR media service

本目录实现 Iris/TurboXML 的媒体执行端，不实现 IVR 业务流程。

## 边界

- Iris 唯一拥有 XML/JavaScript、session、IVR/conference/transfer/call-center
  业务状态和下一步动作选择。
- RoomService 只负责媒体资源寻址、worker route/lease 和 typed command 转发。
- IVR worker 只负责 WebRTC/RTP/PCM、DTMF 和 input window。
- CHTTP H1 WebSocket 只传有界的 typed command/result/event；RTP、PCM 和脚本不经过 CHTTP H1 WebSocket。
- 本模块不加载 XML/JS/content archive，不创建 TurboXML interpreter，也不消费业务事件。

```mermaid
flowchart LR
  Iris[Iris: XML + JS + session owner]
  IrisMQ[Iris CHTTP H1 WebSocket adapter + durable outbox]
  Room[RoomService: media adapter]
  MQ[CHTTP H1 WebSocket typed command/result/event]
  Worker[IVR media worker]
  Media[WebRTC/RTP/PCM/DTMF]

  Iris --> IrisMQ --> MQ --> Room --> MQ --> Worker --> Media
  Media --> Worker --> MQ --> Room --> MQ --> IrisMQ --> Iris
```

## Wire contract

Canonical schema: `schema/turbomedia_ivr_v2.schema`, TIVR schema 2.1.
Schema 2.0 is rejected; both worker and RoomService must upgrade together.
RoomService and worker must be upgraded together after draining active sessions.
Major 1 frames and retired type IDs are rejected before payload decoding; there is
no mixed-version fallback. Message-name suffixes identify semantic revisions, not
the outer schema major. For a rollback, drain active sessions and restore both
processes together with their matching generated bindings and SDK binaries.

- media commands: type IDs `11011..11016`
- media result: `MediaCommandResultV1`, type ID `12007`
- media event: `MediaEventV1`, type ID `13007`
- `provider_session_id` correlates every media fact with an Iris session.
- `call_generation` fences call reuse; `operation_generation` makes media operations
  idempotent; input commands additionally use `input_generation`.

Legacy dispatch/content workflow messages are not the IVR execution contract. The worker
rejects them and requires the typed media protocol.

## Ownership and concurrency

`ivr_worker_t` owns a bounded array of media-call slots. Its explicit operations are
open, play, begin/end/cancel input and close. The worker owns no business state.

A typed session-close result reports success only for an exact live slot whose
transport stop succeeded. A missing slot is `IVR_ENOTFOUND`; an in-progress
transition is `IVR_EBUSY`. If local media is destroyed but transport shutdown
fails, `IVR_EDETACH_UNCONFIRMED` is returned and forwarded unchanged by the
RoomService observer. The retired local resource is not restored to ACTIVE;
the route retains its terminal until the observer accepts it. This is not proof of remote bridge deletion; the application must not
publish a successful CCXML unjoin or resume a dialog based on that failure.
The canonical close API is `ivr_worker_close_media_operation()`: a nonzero
operation generation must be strictly newer than the last operation, and the
worker checks the local admission deadline before reserving CLOSING. The
owner's shutdown drain shares the same slot retirement routine; it does not
fabricate an operation. RoomService retains exactly one outstanding typed
operation per dialog (including play/input), matched by message ID plus
operation generation and the existing full route identity. An overlapping
operation returns BUSY; a mismatched or duplicate result cannot mutate or
settle the route. A deadline is an admission limit, not a promise that an
already admitted remote DELETE has completed before that time.

After authenticated receipt, RoomService settles worker resource accounting
once and keeps a copy of the immutable result in the same bounded dialog
route. An observer returning non-OK has accepted nothing; the existing
adapter poll retries only delivery, without repeating the media command.
Retired routes still consume one route slot until acceptance and do not
count as live worker media. A later worker loss cannot replace an already
received result. Duplicate/mismatched results are rejected even while the
observer is full. The stats expose `pending_media_results`; destruction
returns BUSY rather than silently dropping these received results.

Worker-to-RoomService delivery now uses `MediaResultReceiptV1` (type 12009).
The Worker owner reserves a bounded result slot before executing a command,
fills the outcome once, and sends the head of its ordered outbox until an
exact receipt is accepted. Socket enqueue success is not acknowledgement.
RoomService acknowledges only an authenticated result whose host accepted
ownership. The receipt echoes the complete outcome, including errors. Each
live registered WebSocket route retains its last receipt; an identical
retransmission gets the same receipt without a second host call, while a
conflicting result is rejected. The sender advances only after accepting the
head receipt, so older receipts cannot release a newer result.

Normal result receipts remain scoped to one authenticated route and
connection epoch. A replacement epoch retains the original outbox rather
than re-executing a command or accepting an old normal receipt. Exhausted
result capacity or shutdown with unacknowledged results still fails
explicitly; it does not manufacture a media outcome.
For cross-epoch reconciliation, RoomService retains the old route's
`provider.media.worker_lost` observation until its observer accepts it. The
payload carries the original worker instance and epoch. If an operation
was outstanding, it also carries `operation_outcome: "unknown"`,
`operation_message_id`, `operation_generation` and the numeric
`ivr_media_command_kind_t` `operation_kind`. This is not a command result,
a remote cleanup claim, or a CCXML success event. One delivery is in flight
per route; callback rejection preserves the same event identity and payload.

A replacement epoch cannot bypass reconciliation by reporting zero active
resources while old route facts remain. Completion requires accepted old
facts and current resource accounting. A live SYNCED/RECONCILING worker is
not lost merely because new work is inadmissible. Orphan cleanup accepts
only real ACTIVE, rebindable inventory observations; it cannot promote
OPENING/CLOSING records. These rules preserve explicit unknown outcomes
without inventing a media terminal.

Worker sync and heartbeat now report the bounded count
`pending_recovery_results`. A nonzero count requires RECONCILING even if
active_sessions is zero; it cannot be cleared by RoomService guessing an
outcome. Rebind/cleanup admission and final reconcile completion are fenced
until that count is reported zero. The Worker sends only a recovery
observation for its retained head, with the original worker process
identity, origin epoch, current delivery epoch, command kind, and exact
result. `MediaRecoveredResultV1` (12010) and
`MediaRecoveredReceiptV1` (12011) are distinct from ordinary completion
frames. A normal receipt or stale delivery epoch cannot release an old slot.

RoomService requires the old route facts to be handed off first, then calls
the explicit `on_media_recovery` reconciliation observer. The observer
must match the original operation and accept (or recognize a previously
accepted original fact); it must never blindly turn recovery into a second
workflow completion. Absence or rejection of that observer means no receipt,
and the Worker retains its exact result. The bridge's current-route receipt
and the registry's most recent accepted recovery are bounded by the worker
route and instance. Stop-and-wait replay across a further connection epoch
reissues an exact receipt, not another callback. No live resource counts are
mutated by recovery acceptance; live inventory reconciliation remains explicit.

This is process-local recovery for the same surviving worker instance and
an accepting reconciliation observer. The Iris/provider owner must wire
that observer and retain its original-operation dedup/acceptance evidence.
Cross-process durable outcomes, process restart, explicit remote-resource
cleanup verification, and actual SFU deletion evidence remain in #307.
No older wire protocol fallback or CCXML success event is provided.

Media callbacks copy events into a bounded MPSC-to-single-consumer queue. The application
owner loop serializes those events to CHTTP H1 WebSocket. Queue full returns `IVR_ENOSPC`; shutdown
stops producers, drains owned entries, closes all media calls, then destroys transports.

CHTTP H1 WebSocket connection and management callbacks also only publish immutable events into a
bounded control queue. Only the worker owner loop changes connection generation, health
or drain state. Room bridge callbacks are fenced by the full route token; stop closes
acceptance and discards queued commands before joining the owner so restart begins empty.

Room bridge callbacks receive owning `ivr_media_command_result_t` and
`ivr_media_event_t` values on the bridge owner thread after the authenticated route is
matched. These callbacks may forward facts upstream, but must not decide a workflow action.

## Test doubles

- `tests/test_ivr_worker.c` uses a mock media factory/port/event sink to test lifecycle,
  idempotency, deadlines, input windows, capacity and drain.
- `tests/test_ivr_room_bridge.c` uses real loopback CHTTP H1 WebSocket and DataBind wire frames, while
  mocking only the upstream observer. It verifies route fencing and that media facts do not
  call the Room business handler.
- `ivr_worker --dry-run` checks local worker startup and media control without connecting to the SFU.

## Recorded prompts

Active mode requires configured SFU endpoints and authenticated control channels.
Set `IVR_PROMPT_DIR` to the absolute path of the Worker’s WAV directory. On an
active media dialog, send a `MediaPlayCommandV1` with `text` set to `prompt:welcome`
to play `welcome.wav`. Resource IDs use up to 63 ASCII letters, digits, `_` and
`-`. Files are opened relative to the configured directory. Each file is limited
to 1 MiB and 15 seconds of decoded audio.

The Worker uses the existing miniaudio dependency to decode and resample WAV files
to mono S16 at the configured `IVR_MEDIA_SAMPLE_RATE`. It sends one WHIP frame
every 20 ms and zero-pads the last frame as needed. A successful command result
acknowledges admission. `MediaEventV1` carries `playback.finished`,
`playback.failed`, or `playback.cancelled`. Its payload includes the original
`operation_generation` as a decimal string and `frames_sent` as a count.
`playback.finished` means the local WHIP sender accepted every frame.

The Worker admits one prompt per dialog. A second prompt receives `IVR_EBUSY`.
Restarting the media transport or closing the dialog cancels playback and joins
the sender before retiring the transport. The existing media event channel
forwards terminal events for active routes. A successful close settles the
whole media dialog, including any prompt it owned.

For an SFU room that enforces call-bound grants, the RoomService control
adapter accepts `MediaPromptOpenCommandV1` over mutually authenticated TLS.
Supply the logical call and its generations, a separate `publisher_id`, and a
short-lived `publish_token` issued and bound to that publisher in the SFU.
The adapter selects a ready Worker advertising `prompt-publish`. The Worker uses
the token to open WHIP for that publisher. A connected WHIP leg is enough for
playback, and input-window commands on this leg return `IVR_ESTATE`. Use the
same logical call and generations for playback and close. When binding the
caller's SFU grant, include the publisher's grant ID as `prompt_grant_id` in
`bind_call_media`. The SFU negotiates the publisher's audio in the caller's
WHEP answer. Revoke the publisher grant when the leg is retired.

Embedded media ports can use `play_prompt` to receive the operation identity
and resource together. Factories for managed prompt publishing implement
`create_prompt`, which borrows the publisher ID and token only for the call.
Rebuild embeddings against `IVR_WORKER_ABI_VERSION` 9.

## Live English prompts

The optional `rtc-xml-linnet` preset links the [LinnetTTS v0.3.0](https://github.com/VoxRT/LinnetTTS/releases/tag/v0.3.0)
C runtime. Set `LINNET_ROOT` to the SDK directory containing `include/linnet_tts.h`
and either `lib/linnet_tts.dll.lib` with `bin/linnet_tts.dll` on Windows
(LLVM-MinGW) or `lib/liblinnet_tts.so` on Linux. Deploy the shared library with
the Worker. The regular `rtc-xml` build needs no Linnet SDK.

To assemble the Windows SDK, use the upstream source with the x64 MSVC
Rust toolchain. From the LinnetTTS repository root, run
`cargo build --manifest-path runtime/Cargo.toml --release --locked -p linnet-tts --lib`.
Copy `runtime/linnet-tts/include/linnet_tts.h` and the DLL and import library
from `runtime/target/release` into the respective directories above.
Keep the upstream LICENSE and NOTICE with the SDK.

Keep the SFU, mutual TLS and `IVR_PROMPT_DIR` settings above. Enable speech
by setting all three Worker process variables to local paths from
[weights-v2](https://github.com/VoxRT/LinnetTTS/releases/tag/weights-v2).

| Variable | Example file under the model directory |
| --- | --- |
| `IVR_LINNET_WEIGHTS` | `linnet-en-35m.fp16.safetensors` |
| `IVR_LINNET_TOKENIZER` | `tokenizer.model` |
| `IVR_LINNET_VOICE` | `voices/linnet-en-f1.npy` |

With all three unset, playback remains WAV-only. Partial configuration, a
build without Linnet or failure to load a configured model prevents startup.
Once prepared, the Worker advertises `prompt-text-en` alongside `prompt-publish`.
Use a dedicated `prompt_worker_tenant` for speech. The publisher is allocated
before the VoiceXML menu runs. A selected Worker without speech capability
causes a resource failure on text playback.

On that authenticated prompt publisher, send `MediaPlayCommandV1.text` as
`text:Welcome. Press one to continue.` or use a single VoiceXML segment.

```xml
<prompt bargein="false">Welcome. Press one to continue.</prompt>
```

Allow 1 to 192 ASCII bytes after the prefix, with at least one letter.
The other permitted characters are spaces, periods, commas, exclamation and
question marks, apostrophes and hyphens. Spell out numbers before submission.
The player copies accepted text and streams 20 ms mono frames. A synthesis
failure, expired playback deadline or output exceeding 15 seconds produces
`playback.failed`. Earlier frames may already have reached the caller.
Cancellation joins the playback thread before the dialog is reused.

For the live [integration test](../../docs/ivr-worker-architecture-zh.md#实时英文播报),
set `IVR_TEST_LINNET_DIR` to the directory containing the three example files.

## Build and focused verification

```powershell
slate build --preset debug --tests --target test_ivr_worker
slate build --preset debug --tests --target test_ivr_room_bridge
slate build --preset debug --targets ivr_worker room_service
slate test --preset debug --filter test_ivr_
```

Build the SFU, RoomService and Worker in the same directory as the call-bound
WHIP/WHEP test. The supervisor suite also checks the connection deadline
without relying on network timing.

```powershell
slate build --preset rtc-xml --tests --targets sfu_node room_service ivr_worker test_ivr_media_supervisor test_ivr_whip_transport
if ($LASTEXITCODE -ne 0) { throw "RTC XML build failed ($LASTEXITCODE)" }
slate test --preset rtc-xml --targets test_ivr_media_supervisor test_ivr_whip_transport
```

## Production provider boundary

RoomService 的 Iris outbound provider、durable outbox 与 ORM store 已退役。
当前控制通道只负责 RoomService 与 worker 的媒体命令、结果和事件，不提供数据库持久化。

WHIP/WHEP 是独立 media-edge 协议：信令经 `CHttp::Client`，生产仅允许验证过的 HTTPS
（可选 mTLS），明文只允许显式 loopback 测试。动态 room/call/participant ID 必须按单个 URL
segment 编码；Opus SDP 的 RTP clock 固定为 48000 Hz，与 PCM 处理采样率解耦。

完整状态归属、关闭顺序、容量与恢复契约见
[`../../docs/ivr-production-readiness-design-zh.md`](../../docs/ivr-production-readiness-design-zh.md)，
部署容量见 [`../../docs/ivr-capacity-and-operations-zh.md`](../../docs/ivr-capacity-and-operations-zh.md)。
