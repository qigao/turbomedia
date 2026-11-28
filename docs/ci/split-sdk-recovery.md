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
