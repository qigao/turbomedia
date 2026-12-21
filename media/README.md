# Media components

- [`runtime/`](runtime/module.json) provides `turbo_media_runtime`, the
  shared library for media sources, tracks, and subscriptions. Windows and Linux
  also build the media server runtime into this library.
- [`codec/`](codec/README.md) handles encoded and raw media conversion.
- `containers/` contains the muxer, demuxer, and shared format code.
- `client_processing/` and `player/` implement local processing, demuxing, and decoding.

The [`device_io/`](../device_io/module.json) module groups native capture and
PCM playback with the Android and iOS adapters.

RTSP sessions and parsing live in [streaming/rtsp/](../streaming/rtsp/module.json).
See the [architecture](../ARCHITECTURE.md) for component and platform boundaries.
