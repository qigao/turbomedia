# Windows media ABI cache ownership

The retired Windows MSVC media cache workflow used the monolithic M16 lock,
product-prefixed NuGet packages and an obsolete baseline. Its last observed
CI #59 failed before compiling ports because that baseline no longer matched
the split SDK product.

The native platform workflow installs the TurboMedia manifest using shared
ports and triplets from [vcpkg-cache master](https://github.com/qigao/vcpkg-cache/tree/master).
Windows x64 and ARM64 use their own LLVM-MinGW triplets. The workflow
restores the files cache before vcpkg install and saves it after a successful
install. vcpkg selects compatible ABI archives and builds missing packages
from source. A new installation must be exported with Slate before use.

The previous MSVC workflow is removed, not represented as a passing
qualification. Full native product testing remains part of qualification. The legacy IOCP
source-instrumentation and RTSP kernel gates are separate runtime migrations,
not media-cache producer tests. Their test sources remain in the repository.
See [split SDK recovery](split-sdk-recovery.md).
