# Split SDK native build recovery (#280)

The current native product graph uses released SaltsBase, CMeta, SaltsCNet,
SaltsUtils, SaltsNetUtils and CHttp. The new Platform Build restores the
architecture-matched releases using the shared vcpkg-cache toolchain and
generator actions. The SDK lock retains the exact published Base/CMeta/Utils/CHttp
asset identities reused from the qualified ecosystem. SaltsCNet 0.1.21
(qigao/salts-cnet#306) and SaltsNetUtils 0.1.1 (qigao/salts-netutils#65)
are required release contracts, not invented published assets. Missing releases
fail explicitly; no upstream source checkout or older SDK fallback is admitted.

The media ports are product-owned and include several overlays. Their exact
vcpkg-cache 0.1.9 ABI closure must be published and restored before the full
build can pass. The native workflow uses only-binarycaching; cache misses are
release blockers, never implicit source builds.

The separate M15d and legacy ComponentPlugin qualification workflows still
refer to retired Salts.Native SDKs, and are not qualified by the new native
matrix. Port their genuine runtime cancellation, provider-lifetime and
sanitizer tests to the split CMeta/CNet APIs; retain their existing code and
historical failures until the equivalent tests pass. The independent installed
consumer and private experimental SCTP source probes are not part of normal
native product CI. External public WebRTC service interop is a separate
acceptance task, not a replacement for native CTest.

CHttp 0.1.6 was built against CNet 0.1.20; the planned 0.1.21 adds the legacy
SNMP primitives without changing the production TLS API. The combined native
build remains unqualified until it passes with the new SDK family.

## Current CMeta Plugin runtime migration

The new Linux native CMeta Plugin gate builds the production FFmpeg adapter
and two actual plugin DSOs from the same source graph. It restores only the
published Base/CMeta SDKs, not CNet or NetUtils. Both real MJPEG decoders
produce independent Portal terminals and luma. Stop prevents new leases;
unload remains BUSY even after terminal settlement while the original worker
is inside its wake callback. Only after worker join, decoder disposal and
lease release may each DSO unload. This is a first current-ABI runtime gate,
not a replacement for the existing in-libavcodec, delayed MPEG-2, RTSP or
ACE service-generation cancellation qualification.

The in-function FFmpeg workflow keeps the original standalone patched-codec
cancellation test and now adds the current CMeta Plugin MJPEG cancellation
case: old decoder A is held inside avcodec_send_packet, B progresses and
retires, A receives exactly one cancelled terminal, and its DSO unload is
rejected until the real worker and wake callback join. The older delayed
MPEG-2 ComponentPlugin/ACE generation tests remain in the historical source
and other legacy gates; this new case does not qualify those missing migrations.

The first shared media producer run failed resolving `ffmpeg-bin2c` because the
foundation baseline predates this host port. Use the exact upstream port
recipe as a product-owned overlay, aligned to the existing FFmpeg 8.1.2
source digest, rather than changing the shared baseline for all consumers.

## Current ACE source-runtime migration

Port the original ComponentPlugin tests and RTSP test Provider directly to the
published CMeta::Provider / CMeta::ACE ServiceHost and Configurator types.
The codec request parameters have exact reflected const-object identities and
borrowed pointer ABI metadata. The independent native ACE test uses actual
provider DSOs with scoped publication, copy rejection, generation replacement,
Portal cancellation and drain. Linux full production builds also compile the
original real FFmpeg and delayed MPEG-2 generation tests and existing RTSP DSO
fault-injection tests. This is source migration pending CI; current native ACE
gate does not replace real CNet/FFmpeg/RTSP qualification. The private NativeIO
kernel/IOCP and legacy full-source TSan workflows are still unresolved.

The original real ACE/FFmpeg/CNet generation and delayed MPEG-2 tests now
also build in the native isolated StreamGraph graph, with the deliberately
instrumented Codec for in-send/flush cancellation. This exact scope uses
published CNet 0.1.20 (fixed digest in `ace_codec_qualification`) because
it needs only the established CNet wake API, not the SNMPv3 crypto extension.
It is a separately named qualification, not a release fallback: full
TurboMedia still requires CNet 0.1.21, NetUtils 0.1.1 and the media supplement.

The media producer is qigao/vcpkg-cache#320. Full native CI now selects
`turbomedia-media-v0.1.9-1`, a separate immutable installed-closure release
with the same recipe Git object identities and v0.1.9 foundation. This avoids
runner ABI drift and removes vcpkg bootstrap/resolve/build from native product
CI. The release must include seven qualified profiles and verified archive and
index digests. The current producer Linux x64 #2 staged 23 ABI packages
(10 reused, 13 built); the new matrix and supplement are not qualified or
published yet. An absent supplement is a hard build blocker, not a fallback.

## Native RTSP + instrumented codec gate

The former installed RTSP/DSO consumer workflow builds the same production
RTSP, transport, server runtime and StreamGraph targets in an explicit native
RTSP qualification graph (Linux Release and ASan/UBSan). It restores the
already-published Base/CMeta/CNet 0.1.20/Utils/CHttp pins and host re2c/Lemon,
with no ICE or media-cache dependency. The original RTSP/CNet suite, MPEG-2
DSO fault cleanup, and combined real RTSP callback + in-libavcodec flush
cancellation remain runtime gates. The full product still uses CNet 0.1.21
and the new media supplement; this scoped gate never substitutes them.
The exact published upstream libraries are not source-sanitized. Separate
NativeIO private kernel and full-source TSan evidence remain outstanding.

Media producer CI #3 qualified six profiles, but the native Windows ARM64
FFmpeg configure failed with `Native MSYS builds are discouraged`. The product
overlay selected an explicit MinGW target OS only for x86/x64; ARM64 fell
through to the shell's MSYS OS. FFmpeg n8.1.2's mingw64 branch explicitly
selects ARM64 LIBTARGET for aarch64. Select mingw64 for both 64-bit target
architectures and requalify the changed recipe. No compiler substitution.

## Current NativeIO kernel test source

SaltsBase #26 restores the private same-owner kernel seam in the owning
NativeIO sources. Before those test-only changes, the entire NativeIO
directory is byte-identical to v0.1.11. The RTSP kernel workflow pins
`a065f880c82d36ed0d8f0fa5148dc6955af26c82` explicitly, builds actual production RTSP with
published Base/CMeta/Utils/CNet/CHttp dependencies, and compiles the
original kernel tests with current private `io_impl` / `io_ready_event`.
The Linux epoll, macOS kqueue and Windows LLVM-MinGW IOCP gates now share
one native qualification workflow; no private source is built into the
production SDK. Release and Linux ASan/UBSan are separate profiles. Both
upstream #26 and downstream runtime tests must pass before claiming kernel
coverage. The exact source TSan closure remains outstanding.

## Consolidated native sanitizer qualification

The old M16 released-SDK sanitizer and full-source TSan jobs failed before
compilation, at the retired action/SDK-lock audit. Native RTSP CI #143 already
qualified the migrated Release and ASan/UBSan runtime tests. Remove the duplicate
obsolete released-SDK sanitizer workflow; those actual ASan/UBSan tests remain
required in the native RTSP/ACE workflow. Replace the monolithic source TSan
workflow with strict instrumentation of the exact split first-party release
sources (Base, CNet, CMeta, Utils, CHttp) and the native TurboMedia RTSP/ACE
runtime, without an installed product consumer. Third-party foundation bytes
remain the published v0.1.9 dependency tree; the FFmpeg test source retains
its actual in-function instrumentation and is not compiled with TSan. This
qualification is separate from the full production release SDK closure. No
TSan failure is treated as acceptance; pending actual runtime CI.

## Full-source TSan findings

Native RTSP source TSan #171 successfully built all five pinned upstream
SDKs and TurboMedia from source, then found a real race in
`turbo_media_server_runtime_get_stats` vs the RTSP worker's publish update.
Publish coherent stats under a dedicated short mutex, never traverse the
owner-thread registry from a statistics observer, and never hold the mutex
across a subscriber callback. The original single-owner media registry
contract is explicit; this change does not add multi-writer registry support.
The native runtime adds concurrent stats/owner churn coverage and retains the
real RTSP observer test. TSan remains strict. Exact multi-protocol ownership
and borrowed source lifetimes still require separate architecture work.
Media producer #4 fixed FFmpeg ARM64 but exposed the libvpx ARM64 target
selection bug; use upstream arm64-win64-gcc, not x86 assembly.

## CNet 0.1.22 synchronization

Stable CNet v0.1.22 fixes reciprocal TLS shutdown deadline isolation from
application reads, including retained final sends. Published by successful
CI #526 (46210069245) at 2fe2ba29803d874dd5106998b537d3acd55338fe. Production, standalone ACE/RTSP
qualification and source TSan now use the same CNet release/source. All
seven archive bytes, manifest, release identity and producer are pinned.
SaltsNetUtils must be built against these exact CNet bytes; 0.1.21-based
qualification is not interchangeable. Native media recipe objects are unchanged.
