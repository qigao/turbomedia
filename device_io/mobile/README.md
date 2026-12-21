# Mobile Platform Media Layer

This directory stages the mobile media platform layer migrated from
`turbo-webrtc/media`.

Current scope:

- `ios/`: iOS VideoToolbox hardware codec, mobile optimization helpers, and
  Swift wrapper.
- `android/`: Android MediaCodec hardware codec, mobile optimization helpers,
  JNI bridge, and Java wrapper.

These sources are not wired into the default `turbo_media` target yet. The
capture, mobile optimizer, hardware codec, JNI, Java, and Swift staging code has
been narrowed away from the old TurboWebRTC media-engine APIs.

Current adaptation status:

- [Capture/Playback](../capture_playback/README.md) owns the native devices.
  Android MediaProjection uses `<turbomedia/capture_android.h>` for the Java
  Surface handoff. The iOS SDK stages the Capture/Playback library alongside
  the VideoToolbox and optimizer archive.
- iOS and Android mobile optimizer/monitor declarations have been moved behind
  the staged [`turbo_mobile.h`](turbo_mobile.h) header, removing their dependency on
  the old `turbo_media_engine.h` header.
- iOS and Android hardware codec files have been moved behind the staged
  [`turbo_mobile_codec.h`](turbo_mobile_codec.h) interface, removing their dependency on
  the old WebRTC codec registry and `turbo_frame_t` type.
- Android JNI is limited to ScreenCapture and MobileOptimizer staging bindings.
  Older MediaEngine, Simulcast, and Recorder Java classes are compatibility
  stubs and no longer declare native methods.
- iOS Swift staging code now wraps the mobile optimizer only.
- The parent Slate manifest selects `turbo_media_ios` or `turbo_media_android` for the target platform.

Build from the repository root with `slate install --preset release --platform android-arm64 --components runtime,dev --prefix out/android-sdk`. Set the split SDK roots and vcpkg triplet for the selected ABI. The Android and iOS build scripts stage individual architectures in `install/<arch>`. On macOS the iOS script uses Xcode to assemble the selected slices into an XCFramework.

For several architectures in one invocation, set `TURBOMEDIA_SDK_ENVS` to a directory containing one `<slate-platform>.env` file per target, with the matching split SDK roots and `VCPKG_INSTALLED_DIR` as `KEY=value` lines. For a single ABI, export those values directly and set `ABIS=arm64-v8a` (Android) or `ARCHS=arm64` (iOS). The CI lock supplies Android arm64 and x64. Android x86 and iOS require separately provisioned target SDKs.

Known remaining work:

- Validate the platform targets on iOS and Android devices.
