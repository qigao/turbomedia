# Capture and playback

`turbo_media_capture_playback` is the TurboMedia Slate target for camera,
microphone, screen capture, and PCM playback. Device callbacks deliver borrowed
buffers. A consumer that keeps a frame after the callback returns must copy it
into its own storage. Playback copies submitted PCM into a bounded queue and
reports the number of bytes accepted. The caller serializes device lifecycle
operations according to the public headers.

| Platform | Native capture | PCM playback |
| --- | --- | --- |
| Windows | Media Foundation camera, DXGI screen, miniaudio microphone | miniaudio |
| Linux | V4L2 camera, PipeWire/X11 screen, miniaudio microphone | miniaudio |
| macOS | AVFoundation camera, ScreenCaptureKit screen, miniaudio microphone | miniaudio |
| Android | Camera2 NDK camera, OpenSL ES microphone, ImageReader screen | miniaudio |
| iOS | AVFoundation camera and microphone, ReplayKit screen | miniaudio |

Android integrations manage MediaProjection and attach its virtual display to
the Surface obtained through `<turbomedia/capture_android.h>`. iOS applications
manage camera and microphone permissions and audio session policy. ReplayKit
reports start and stop completion asynchronously.

## Build and use

Use `<turbomedia/capture.h>` and `<turbomedia/playback.h>`. The module uses the
project's target-matched Salts core SDK for threading, clocks, logging, and the
PCM ring. The regular vcpkg manifest provisions the existing miniaudio and
libyuv dependencies. Linux builds also require the PipeWire/SPA and X11
development headers. Apple builds require the matching Xcode SDK and system
frameworks.

From the TurboMedia root, build or install the target with the selected platform
and the SDK roots described in the project README.

```sh
slate install --preset release --platform windows-x64 --target turbo_media_capture_playback --components runtime,dev --prefix out/capture-playback-sdk
slate test --preset release --platform windows-x64 --targets capture_exposure_windows_test playback_buffer_test playback_lifecycle_test
```

An installed Slate consumer can import
`share/slate/turbo_media_capture_playback/pkg.json` from the install prefix. An
iOS Slate install stages `libturbo_media_capture_playback.a` for the selected
slice. Xcode integrations that link the archive directly also link the
target-matched Salts core and the frameworks listed in the iOS variant.

## Source ownership

The native backends and lifecycle tests moved from SaltsBase into this module.
Keeping the platform code here lets JNI, Player, ClientProcessing, and WebRTC
ship the same device implementation and evolve it together. The static archive
works as a link dependency for desktop and Android shared libraries and for
iOS static SDK slices. The existing C function signatures, callback lifetimes,
and result values carry over. Consumers switch their Slate dependency and
include paths together. This module can be rolled back with its consumer
migration as a single change.
