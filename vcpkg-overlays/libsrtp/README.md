# libSRTP with external crypto tables

This overlay is copied from the vcpkg `libsrtp` 2.8.0 port at vcpkg commit
`a51bb4d1434e6d0927ff79db8033bed8522b85df`. The upstream port was last
changed by commit `fb31f0bb58ab5e3b3dee4e74eaab3c9b2647801c`.
The original adapter comes from TurboMedia commit
`c7f3bd64cd98b4192f216a15701d41fc730377a5`. The Winsock patch matches SSRC
format arguments to their format specifier for LLVM-MinGW.

Port revision 2 builds only the static libSRTP archive. It installs the
allocator, cipher, auth and known-answer test declarations used by
[`srtp_crypto.c`](../../webrtc/common/srtp/srtp_crypto.c). This translation
unit is built once in `turbo_media_rtc` against the public Salts Crypto SDK.
The SDK provides CTR streaming, AES-GCM and resettable HMAC-SHA1. libSRTP
keeps its own key derivation, replay checks and test vectors. The archive
depends on the RTC adapter to supply the cipher/auth tables at link time.
DTLS-SRTP profile negotiation and key export remain in Salts Crypto.

ICM preserves partial CTR blocks between calls. GCM owns and reuses copied AAD,
bounded by libSRTP's INT_MAX packet-length domain, including SRTCP's separate
trailer contribution. IV reset starts a new packet. Teardown wipes retained
state. See the [ownership and rollback notes](../../webrtc/docs/arch-en.md).

When updating this overlay, refresh it from the matching vcpkg `ports/libsrtp`
directory, reapply the external table and export changes, then run the Slate
`turbo_media_test_srtp` target for all four public profiles, both DTLS roles and
for RTP/SRTCP, including authentication failure/recovery. libSRTP initialization
also runs its own independent cipher/auth known-answer vectors. Publish the new
recipe through the existing media cache producer before cache-only consumer CI.
