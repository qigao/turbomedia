# TurboMedia

TurboMedia 是一个 C11 多媒体框架，覆盖 SIP 语音、编解码、封装/解封装、流媒体协议、
FFmpeg 图式流水线以及 WebRTC/RTC 媒体处理。项目默认 fail fast：必需依赖、
非法配置和不受支持的执行路径都会明确失败，不做静默降级。

桌面和 Android 软电话、会议客户端、客服 Web 工作台已迁到 `C:\projects\cpp\remote` 下的
`sip-client`、`meeting`、`call-center`。客户端构建和浏览器回归入口见 `remote/README.md`。
本仓库继续维护 SIP、RTC、设备库、会议信令、客服服务和 SIP 网关。

## 当前能力

| 模块 | 已实现能力 | 主要目标 |
| --- | --- | --- |
| Codec | H.264、H.265、VP8、VP9、Opus、G.711 μ-law/A-law | `turbo_media_codec` |
| Muxer/Demuxer | FLV、MP4/fMP4、MKV/WebM、MPEG-TS/PS | `turbo_media_muxer`、`turbo_media_demuxer` |
| SIP | 事务和对话、账户注册、语音通话、MESSAGE | `turbo_media_sip`、`turbo_media_sip_client` |
| Media Runtime | 媒体源、轨道、订阅和桌面服务器运行时 | `turbo_media_runtime` |
| RTSP | 协议解析、客户端和服务端会话 | `turbo_media_rtsp`、`turbo_media_server_rtsp` |
| Streamer | HLS、DASH、RTMP、HTTP-FLV | `turbo_media_streamer` |
| StreamGraph 媒体适配器 | YAML 图编译、FFmpeg 文件/HLS/RTSP 输入、转封装与转码、Runtime/RTP 中继与转码 | `turbo_media_streamgraph_media` |
| Capture/Playback | 本地设备采集和 PCM 播放 | `turbo_media_capture_playback` |
| Player | 文件、网络媒体解复用和解码 | `turbo_media_player` |
| Mobile | Android、iOS 原生适配和 SDK 打包 | `turbo_media_android`、`turbo_media_ios` |
| WebRTC/RTC | SDP、DataChannel、ICE、信令、RTP/RTCP、SRTP、jitter、NACK、TWCC、simulcast | `turbo_media_webrtc`、`turbo_media_rtc` |

`media/containers/common/codec_helpers` 继续服务原有 muxer、demuxer 和 streamer 的码流转换；
一般文件或网络源之间的格式、编解码与传输转换由 `turbo_media_streamgraph_media`
通过 FFmpeg 图执行，两套状态不会混在同一处理分支。

源码按协议和共享能力组织：

| 目录 | 职责 |
| --- | --- |
| [sip/](sip/module.json) | SIP 信令、客户端、SDP、RTP/RTCP、RTP ICE 和 SDK 消费示例 |
| [streaming/](streaming/module.json) | RTSP、HLS、DASH、RTMP、HTTP-FLV 和 FFmpeg 流媒体管道 |
| [webrtc/](webrtc/docs/README.md#build-layers) | RTC 核心、独立的 RTC 客户端与服务端，以及上层通信应用 |
| [streaming/transport/](streaming/transport/module.json) | 流媒体 CNet/HTTP 传输与 RTSP、DataChannel 共用的 CNet 发送适配 |
| [media/](media/README.md) | 共享编解码、封装、播放、设备适配和媒体服务运行时 |

## 构建

### Slate 和 Ninja

Windows LLVM-MinGW 使用与 CI 一致的 Slate 0.1.28 和 Ninja。旧版 0.1.26 无法解析 RTC 预设的 `features` 字段。
将拆分 SDK、TurboMedia 的 vcpkg 安装根和宿主工具路径传入构建进程，或填入 `.env`。
`VCPKG_INSTALLED_DIR` 的下一层应为
`qigao-x64-windows-llvm-mingw`。`RE2C_ROOT` 和 `LEMON_ROOT` 指向各自宿主包的
`tools/windows-x64` 目录。IVR schema 使用 `SALTS_UTILS_ROOT` 中的 `salts-idlc` 生成。
进程输出断言和监控台端到端测试需要 Python 3。
[Slate 配置](slate.json) · [环境变量示例](.env.example)

先将 `VCPKG_INSTALLED_DIR` 和 `LLVM_MINGW_ROOT` 设置为当前 PowerShell 环境变量，并将 `pkgconf` 加入 PATH。下列命令让 Slate 从目标 triplet 的 port 清单和 pkg-config 元数据导出媒体 SDK。单个 port 的版本见 vcpkg 安装清单。可将输出路径保存为项目 `.env` 的 `MEDIA_SLATE_ROOT`。切换架构或使用 debug 端口时，请使用对应的 `--platform`、`--preset` 和独立安装目录。

```powershell
$env:MEDIA_SLATE_ROOT = Join-Path $PWD out/media-slate-sdk
slate install --root slates --preset release --components runtime,dev --prefix $env:MEDIA_SLATE_ROOT
```

```powershell
slate doctor --preset release
slate build --preset release
slate build --preset debug
slate test --preset release --list
slate test --preset release
slate test --preset benchmark --label performance
slate run --preset release --target codec_g711_smoke
slate install --preset release --components runtime,dev --prefix out/slate-stage
```

Slate 可构建 StreamGraph、媒体、SIP、流媒体、WebRTC 和桌面应用。普通测试使用
`release` 或 `debug`（配合 `slate test` 或 `slate build --tests`），性能测试使用 `benchmark`。Slate 安装目录包含本机产物、
运行时依赖、公开头文件和服务配置示例。下游通过 `share/slate/<target>/pkg.json` 导入 SDK。StreamGraph FFmpeg 适配器由 Orbit 的 `media-sdk` preset 导出。Windows 的 SIP 客户端包名为 `turbo_media_sip_client`，其他平台的静态包名为 `turbo_media_sip_client_static`。

Slate IDE 扩展按各自的 `slate.json` 加载子项目，CLI 读取对应项目根目录的 `.env`。单独打开或生成子项目时，可以在其 `.env` 配置下列变量，也可以从启动 IDE 或 CLI 的进程传入。Windows 子项目都需要 `LLVM_MINGW_ROOT`。

| 子项目 | 所需配置 |
| --- | --- |
| `slates`、`slates/qualification/ffmpeg-port` | `VCPKG_INSTALLED_DIR` 指向包含目标 triplet 的 vcpkg 安装根。 |
| `streamgraph` 的 FFmpeg preset | `MEDIA_SLATE_ROOT` 指向 `slate install --root slates` 导出的媒体依赖 SDK。 |
| 已安装 SDK 消费者 | `TURBOMEDIA_ROOT` 指向包含被测 TurboMedia `pkg.json` 的安装目录。按各自的 `slate.json` 同时填写所需的 Salts SDK 路径。 |
| `slates/qualification` | `TURBOMEDIA_QUALIFICATION` 指向要验证的清单，例如该目录的 `ace.json`，并按该清单配置 Salts SDK。 |

添加媒体依赖后，从当前 vcpkg 安装根重新导出媒体 SDK，再将根项目的 `MEDIA_SLATE_ROOT` 指向该目录。安装 TurboMedia 供子项目测试时使用 `runtime,dev` 组件，以同时安装动态库和 `pkg.json`。

### 其他平台

TurboMedia 只有一套构建图，不要求调用方选择产品 profile。平台决定可用能力：

| 平台 | 正常构建能力 |
| --- | --- |
| Linux / Windows | MediaRuntime（含服务器）、设备 I/O、RTC/WebRTC、Player、Streamer、StreamGraph 媒体适配器、桌面 RTC 应用 |
| Android | MediaRuntime（媒体源）、设备 I/O、RTC/RTCClient、Player、mobile adapter |
| macOS | MediaRuntime（媒体源）、设备 I/O、RTC/RTCClient、Player |
| iOS | MediaRuntime（媒体源）、设备 I/O、RTC/RTCClient、Player、mobile adapter |

Slate 在本机选择原生平台，也可以显式指定，例如 `slate build --preset release --platform linux-arm64`。
Android 使用 `android-arm64` 或 `android-x64`，并将 `NDK_LLVM_ROOT` 指向 NDK 的宿主 LLVM 目录。每个目标架构都需要相匹配的拆分 SDK 与 vcpkg triplet。iOS 还需要 Xcode 和对应架构的 SDK。当前锁定发布仅提供 Android arm64、x64；Android x86 和 iOS 需要另行提供同架构的上游 `pkg.json` 和媒体端口。

TurboMedia 在 [采集与播放模块](device_io/capture_playback/README.md) 内维护平台设备后端。Linux/Windows 额外构建桌面媒体服务。

主要共享依赖包括 FFmpeg（含 `openh264`、`opus`、`xml2` feature）、
OpenH264、x265、libde265、libvpx、Opus、SaltsBase、SaltsUtils、SaltsCNet、
CMeta、SaltsNet ICE、Chttp、libSRTP 和 usrsctp。
JWT 和 RTSP Digest 使用 `Salts::Crypto`。WebRTC 使用 `Salts::Crypto` 协商 RFC 5764 `use_srtp`、验证 SDP 指纹和导出 SRTP 密钥。
`SALTS_CNET_ROOT` 还须提供流式 AES-CTR 接口（`salts_crypto_aes_ctr_create`、
`salts_crypto_aes_ctr_update`、`salts_crypto_aes_ctr_reset`、`salts_crypto_aes_ctr_destroy`）
和 `salts_crypto_hmac_reset`。[SaltsCNet 0.1.32](https://github.com/qigao/salts-cnet/releases/tag/v0.1.32) 已提供这些接口。
从本项目的 libSRTP 2.8.0#2 overlay 重建静态库并重新导出 `MEDIA_SLATE_ROOT`。
旧版媒体 SDK 的加密实现已内置在归档中，不能复用。详见[适配器说明](vcpkg-overlays/libsrtp/README.md)。

拆分 SDK 从 `SALTS_BASE_ROOT`、`CMETA_ROOT`、`SALTS_CNET_ROOT`、
`SALTS_UTILS_ROOT` 和 `CHTTP_ROOT` 加载，版本由 `.env` 选择。
完整构建还需要 `SALTSNET_ROOT` 提供以同一拆分 SDK 构建的 ICE 目标。
拆分 SDK 的版本以[发布锁](ci/sdk-lock.json)为准。媒体端口使用 vcpkg-cache `master` 上的共享 overlay。
[SaltsNetUtils 0.1.10](https://github.com/qigao/salts-netutils/releases/tag/v0.1.10) 与 CHttp 0.2.10 使用同一组 SDK，
包括 SaltsBase 0.1.17（发布编号 `484809237`）、CMeta 0.1.19、SaltsCNet 0.1.32 和 SaltsUtils 0.1.20。
SaltsBase 存在同名但内容不同的旧包。`ci/restore-split-sdks.py` 按发布编号隔离归档和安装目录，核对上游提交及摘要。
Slate 从已加载的 SaltsCNet SDK 暂存共享运行时。升级时一并切换六个 SDK 路径，使用新构建目录。
`rtc-xml` 使用 [TurboSCXML 0.2.0](https://github.com/qigao/turbo-scxml/releases/tag/v0.2.0)
及相同的基础依赖。部署前请阅读 [IVR 构建与迁移说明](webrtc/docs/ivr-worker-architecture-zh.md)。
回滚时恢复先前的 TurboMedia 版本和整套 SDK 路径。
使用已安装的 `turbo_media_webrtc` 或 `turbo_media_rtp_ice` Slate 包时，按包内的 `dependencyVersions` 导入上游包。SaltsICE 自行提供 ICE 头文件和运行时。
`CHTTP_ROOT` 指向带 generation-bound WebSocket abort 的正式 SDK。历史迁移与
信令配额生命周期见 [SDK 迁移设计](docs/superpowers/specs/2026-09-05-salts-dependency-refactor-design.md#2026-11-21-拆分-sdk-与共享缓存)。
IVR schema 由 `salts-idlc` 重新生成，当前协议要求 RoomService 与 worker 同步升级。
Windows 使用 `LLVM_MINGW_ROOT` 指定 LLVM-MinGW。

### Windows LLVM-MinGW 共享依赖

将 [`.env.example`](.env.example) 中的设置及本机安装路径载入构建环境。
`VCPKG_CACHE_REPOSITORY_ROOT` 指向 [vcpkg-cache](https://github.com/qigao/vcpkg-cache/tree/master)
的干净 `master` 检出目录。首次使用 `git clone --branch master --single-branch https://github.com/qigao/vcpkg-cache.git "$env:VCPKG_CACHE_REPOSITORY_ROOT"`，
后续在该目录运行 `git pull --ff-only`。本项目直接加载其中的 `ports` 和 `triplets`，
无需设置缓存版本、Git registry 基线或下载媒体 Release。Microsoft vcpkg 的
`builtin-baseline`、工具校验和拆分 SDK 的发布锁继续生效。

`VCPKG_ROOT` 指向该 checkout 的 `vcpkg-scripts-revision.txt` 和 `vcpkg-tool-version.txt`
指定的 Microsoft vcpkg 工具目录。Windows 建议用短路径，避免 Git 检出历史端口时超过文件名上限。
配置 LLVM-MinGW 的目标与宿主工具链后，在项目根目录执行与 CI 相同的安装命令。
Python 和 vcpkg 读取进程环境，运行前应导出上述变量。

```powershell
$env:VCPKG_INSTALLED_DIR = Join-Path $PWD build/vcpkg-installed
python ci/setup_vcpkg.py --install-root "$env:VCPKG_INSTALLED_DIR" `
  --triplet "$env:VCPKG_TARGET_TRIPLET" --host-triplet "$env:VCPKG_TARGET_TRIPLET"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
```

跨平台构建时用宿主 triplet 替换 `--host-triplet`。切换工具链、目标平台或端口后，
使用独立的安装目录并重新执行上文的 `slate install --root slates`，更新 `MEDIA_SLATE_ROOT`。
`RE2C_ROOT` 和 `LEMON_ROOT` 指向 vcpkg-cache 发布的共享宿主工具包，Slate 从 `RE2C_ROOT` 加载 re2c。Lemon 使用同一包中的程序和模板。
`VCPKG_BINARY_SOURCES` 可供多个项目使用同一二进制缓存。

安装根包含目标 triplet。vcpkg 根据端口源码、补丁和目标工具链生成 ABI 缓存键。
可用 `slate doctor --preset release` 核对实际选用的 SDK 路径。
旧版 SDK 的回归需要使用相应的旧版 TurboMedia checkout 及其 SDK 配置。

构建 Linux 桌面采集需要 `pkg-config`、
`libpipewire-0.3-dev`、`libx11-dev` 和 `libxext-dev`。

## StreamGraph 媒体图

Orbit 维护 StreamGraph、CFlow 桥接、FFmpeg 和 Runtime/RTP 媒体适配器，以及
`turbo_streamgraph_run`。TurboMedia 的 `orbit-sdk` 预设为这些应用导出依赖库。
SDK 构建、v2 YAML、CLI 和示例见 [Orbit 媒体适配器指南](https://github.com/qigao/Orbit/tree/master/streamgraph/media)。
TurboMedia 的 RTSP 和插桩测试使用 `ORBIT_SOURCE_ROOT` 指向 Orbit checkout。
CI 默认检出同组织的 Orbit 仓库。可用 `ORBIT_REPOSITORY` 和 `ORBIT_REF` 指定仓库与版本。

## WebRTC 信令 TOML

信令服务示例配置位于
[signaling.toml.example](webrtc/app/signaling_server/config/signaling.toml.example)。
配置优先级为：

```text
内置默认值 < TOML 文件 < 命令行参数
```

加载器执行严格 schema 和类型校验：

- 未知 section 或 key 立即失败；
- 类型、整数范围或语义不合法立即失败；
- 加载是事务式的，失败不会部分修改现有配置；
- TOML 字符串由配置对象持有，并由
  `signaling_server_config_cleanup()` 统一释放；
- WebSocket 与管理 API 均可加载 PEM 证书/私钥并在进程内提供 WSS/HTTPS；
- JWT 和 Redis 仍是保留配置，启用这些路径会明确失败。

信令服务应用是根工程 `webrtc/app` 下的构建目标；配置与 WSS/HTTPS
生命周期分别由 `turbo_media_test_signaling_config` 和
`turbo_media_test_signaling_lifecycle` 验证。

## RTC 服务进程

`webrtc/app` 属于 Linux/Windows desktop-service capability：

- `sfu_node`：WebRTC 会话、媒体发布/订阅、分层转发、录制和节点 drain；
- `room_service`：房间事实源、SFU 节点路由、状态重放和会议策略。

`sfu_node` 的 PeerConnection 路径使用 SaltsNet ICE agent，并由
`SaltsNet::ICE` 和 `Salts::CNet` 作为 RTC 目标的显式私有依赖提供
candidate gathering、connectivity checks、selected-pair I/O 与关闭排空。

两个进程依赖仓库内 `turbo_media_rtc_apps` 提供的房间/SFU/录制模型层
（`turbo_room_service`、`turbo_sfu_node`、`turbo_recorder` 与底层
`turbo_sfu`，源码位于 `webrtc/src/{conference,sfu,recording}`），
不再需要外部 TurboRTCApps SDK 或 `TURBORTC_ROOT`：

```powershell
slate build --preset release --targets sfu_node room_service
```

示例配置：

- [sfu_node.toml.example](webrtc/app/sfu_node/config/sfu_node.toml.example)
- [room_service.toml.example](webrtc/app/room_service/config/room_service.toml.example)

两个加载器均执行严格 section/key/type/语义校验，并以事务方式提交配置。
运行时优先级为：

```text
内置默认值 < TOML 文件 < 环境变量 < 命令行参数
```

配置字符串归配置对象所有，进程退出或测试结束时分别调用
`sfu_node_app_config_cleanup()` 和 `room_service_app_config_cleanup()`。控制令牌
可以写入 TOML，但生产部署应优先通过帮助信息中列出的环境变量或命令行注入，
避免把真实凭据提交到仓库。

两个进程都支持 `--dry-run`；该模式只完成优先级合并、严格校验和最终配置打印，
不会创建监听器或后台线程。

应用在根 Slate 工程注册后，配置测试和进程级测试可单独运行：

```powershell
slate test --preset release --filter sfu_node
slate test --preset release --filter room_service
```

这些本地测试验证配置、控制 API、房间/SFU 同步、媒体转发与录制，不代表已经
完成公网浏览器矩阵、TURN、弱网、容量、长稳或多节点故障验收。

## 测试

最小相关测试可单独运行：

```powershell
slate test --preset release --filter turbo_media_test_signaling_config
```

公网 HLS 兼容性测试默认关闭。显式运行时必须同时提供固定测试根地址：

```powershell
$env:TURBO_MEDIA_RUN_PUBLIC_HLS_TESTS = '1'
$env:TURBO_MEDIA_PUBLIC_HLS_ROOT = 'https://mtoczko.github.io/hls-test-streams'
slate test --preset release --filter turbo_media_test_hls_public
```

启用公网测试但未提供根地址时会立即失败。

## 按应用安装

Windows 构建可将 SFU 媒体节点安装到独立前缀。安装内容包含可执行文件、TOML 配置示例和依赖 DLL。

```powershell
slate install --preset release --target sfu_node --components runtime --prefix out/sfu
```

转码工具 `turbo_streamgraph_run` 通过 [Orbit 媒体适配器](https://github.com/qigao/Orbit/tree/master/streamgraph/media) 安装。

需要嵌入音视频编解码的
应用可分别安装 [`AudioCodec` 和 `VideoCodec`](media/codec/README.md#嵌入式-sdk)。

### SIP 语音组件

`turbo_media_sip` 处理 SIP 消息、事务和对话。应用通过 `sip_transport_t`
接入信令传输。`turbo_media_rtp` 处理 RTP/RTCP，媒体端点、端口和收发队列由应用自行管理。
`turbo_media_sdp` 协商媒体地址和格式，`turbo_media_audio_codec` 编解码 PCM。
设备采集和播放由 `turbo_media_capture_playback` 提供。

应用使用 `<sip-registration.h>` 创建注册对象，并在信令线程中用单调时钟调用
`sip_registration_poll`。将来自选定 registrar 或代理的响应交给 SIP agent。
注册支持 `401/407` Digest、`423 Min-Expires` 及按服务器确认的 Contact 到期时间续租。
UDP registrar 改写本地 Contact 时，SDK 用该事务的 `Via received/rport` 核对公网绑定。
检查状态中的 SIP 响应码和本地错误。需要主动撤销绑定时调用
`sip_registration_unregister`，继续驱动 poll，直到收到 `SIP_REGISTRATION_INACTIVE`。
销毁注册对象会停止本地续租，服务端绑定按原期限到期。

将 SDK 安装到同一前缀，然后用独立的 C 和 C++ 应用验证导出的包。

```powershell
slate install --preset release --components runtime,dev --prefix out/sdk
$env:TURBOMEDIA_ROOT = (Resolve-Path out/sdk).Path
slate test --root sip/tests/installed_voice_consumer
```

在消费工程的 `slate.json` 中将各组件的 `pkg.json` 列入 `libraries`，
然后在应用的 `private.deps` 中列出目标名。见 [消费工程](sip/tests/installed_voice_consumer/slate.json)
和 [应用目标](sip/tests/installed_voice_consumer/module.json)。

组件消费需要匹配的 SaltsBase、CMeta、Opus 和 SaltsCNet SDK 中的 `Salts::Crypto`。
应用选用 CNet 作为网络后端时，单独链接 `Salts::CNet`。许可和第三方声明随组件安装至
`share/TurboMedia`。从旧版升级时，SIP 调用方链接 `turbo_media_sip`。RTP 调用方链接
`turbo_media_rtp`，包含 `<turbo_rtp_packet.h>` 并使用 `rtp_packet_parse` 和
`rtp_packet_serialize`。RTP 包结构的 ABI 已变更，升级时需重新编译和链接调用方。
安装后验证入口见 [`installed_voice_consumer`](sip/tests/installed_voice_consumer)。

#### ICE/STUN/TURN 媒体传输

需要媒体 NAT 穿透时，额外安装并链接 `turbo_media_rtp_ice`。它依赖 `RTP`、`SDP`
和 `salts-netutils` 提供的 `SaltsNet::ICE`。使用 `SALTSNET_ROOT` 选择 SDK，并按该版本的
发布说明配置配套依赖。SIP 信令仍通过 `sip_transport_t` 单独收发。

在消费工程中额外导入 `share/slate/turbo_media_rtp_ice/pkg.json`，并将 `turbo_media_rtp_ice` 加入应用依赖。

在应用的媒体线程创建 `<turbo_rtp_ice.h>` 传输，使用 `ice_config_t` 配置 STUN/TURN
和 ICE 角色。先收集候选并写入本地 SDP，通过 SIP 交换 offer/answer，再导入对端媒体段
并执行连通性检查。连接后，用 `turbo_rtp_ice_send` 发送 RTP/RTCP，用
`turbo_rtp_ice_poll` 驱动接收和 consent。当前支持 UDP、完整候选交换和协商后的
`rtcp-mux`。用 `slate test --preset release --filter turbo_media_test_sip_uac_e2e` 运行回环测试。
为回环 TURN 服务设置 `TURBO_MEDIA_TEST_TURN_PORT` 后，测试仅通过 SDP 交换中继候选，
并检查选中路径与双向 RTP/RTCP。 [回环测试](sip/tests/test_sip_uac_e2e.c)

#### SIP 客户端 API

`turbo_media_sip_client` 是可选的 SIP 语音客户端，入口为 `<turbo_sip_client.h>`。
Windows 提供 DLL 和匹配工具链的导入库，其他平台提供静态库。
它将账户、呼入、拨号、接听、取消、挂断和 MESSAGE 组织成一个客户端实例。
每个实例持有一个账户和一个当前通话。通话结束后释放句柄即可再次拨号。
INVITE、BYE 和 MESSAGE 遇到 `401/407` 可用账户凭据自动重试。
客户端为每个已接纳的分叉应答发送 ACK，保留第一个应答的对话，并对其他对话发送 BYE。

Windows 语音客户端通过 `share/slate/turbo_media_sip_client/pkg.json` 导入。
应用目标依赖 `turbo_media_sip_client`，部署时将 SDK 的运行时 DLL 放在可执行文件旁。

配置中的 `signaling` 管理 SIP 路由和收发，`media` 独立管理 RTP/RTCP 端点和传输。
应用从同一个 owner 调用 `turbo_sip_client_poll` 和输入接口，传入单调毫秒时钟。
回调的报文和 PCM 只在当前调用期间有效，需要异步使用时由接入层复制。
应用在事件回调返回后执行接听或挂断。PCM 每帧为 20 ms，G.711 为 8 kHz 单声道，
Opus 为 48 kHz 双声道。`media.prepare` 配置本地 SDP，`media.start` 在通话建立后
应用双方的媒体参数；接入 ICE 时，媒体 owner 可以通过 `RTPICE` 驱动检查和收发。
主动退出时先挂断并注销，继续 poll 直到收到终态，再销毁客户端。

当前客户端工作于完整 UDP SIP 报文、预先提供 SDP 的 INVITE 和单路 RTP/AVP 语音，
支持 PCMU、PCMA 和 Opus。
TCP/TLS 信令、SRTP、早期媒体和 DTMF 仍需相应的部署支持及互通验证。
调用方继续使用原有协议组件时可独立管理事务、媒体和设备。
[公开 API](sip/client/include/turbo_sip_client.h) ·
[接入与回归示例](sip/tests/test_sip_client.c)

## 文档与示例

- [快速入门](QUICKSTART.md)
- [架构设计](ARCHITECTURE.md)
- [媒体组件源码](media/README.md)
- [StreamGraph 媒体适配器](https://github.com/qigao/Orbit/tree/master/streamgraph/media)
- [Codec](media/codec/README.md)
- [WebRTC 文档索引](webrtc/docs/README.md)
- [可编译示例](examples/)
- [测试说明](docs/testing.md)

文档若与公开头文件、测试或当前构建结果冲突，以代码和可复验测试为准。
