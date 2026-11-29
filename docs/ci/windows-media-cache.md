# Windows media ABI cache ownership

The retired Windows MSVC media cache workflow used the monolithic M16 lock,
product-prefixed NuGet packages and an obsolete baseline. Its last observed
CI #59 failed before compiling ports because that baseline no longer matched
the split SDK product.

Media cache production now belongs to [qigao/vcpkg-cache#320](https://github.com/qigao/vcpkg-cache/pull/320),
tracked by [#319](https://github.com/qigao/vcpkg-cache/issues/319). It uses the
same immutable product manifest, host/target triplet and LLVM-MinGW
infrastructure as the normal native build. Windows x64 and ARM64 are separate
producer profiles; neither may consume MSVC ABIs. The producer stages exact
ABI archives using shared curl tooling. The product CI remains cache-only.

The previous MSVC workflow is removed, not represented as a passing
qualification. The separate immutable media supplement and full native
product CTest remain release blockers until qualified. The legacy IOCP
source-instrumentation and RTSP kernel gates are separate runtime migrations,
not media-cache producer tests. Their test sources remain in the repository.
See [split SDK recovery](split-sdk-recovery.md).
