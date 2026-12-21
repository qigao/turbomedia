# SIP ↔ WebRTC 网关

独立进程 `sip_gateway` 位于 `webrtc/app/sip_gateway/`。它终结 PBX trunk 的 SIP 信令和 RTP/RTCP，并为浏览器建立一条双向 WebRTC PeerConnection。每通呼叫由网关绑定一条 SIP leg 和一条 RTC leg。SIP 对话、RTC 协商和媒体转发分别使用各自的状态与时钟。

当前实现通过一个 SIP agent 支持最多四路通话，每路绑定独立媒体会话和音频 RTP/RTCP 端口对。启用 H.264 后，每个通话槽另预留视频端口对。SIP 音频默认使用 PCMU，也可配置为 PCMA。RTC 直连独立协商 PCMU、Opus 或 PCMA。默认容量为一通，部署参数和信令接口见[网关使用说明](../../webrtc/app/sip_gateway/README.md)。

WSS 服务端把证书和密钥交给 Chttp，由 CNet 传入 Salts Crypto。使用当前锁定的 SaltsCNet 0.1.32 时，网关默认使用标准 TLS，可通过 `TURBOMEDIA_SIP_GATEWAY_TLS_PROFILE` 显式选择 `shangmi13` 或 `tlcp11`。使用支持自动选型的 CNet SDK 时，网关默认在启动时按部署凭据选择协议。RSA/ECDSA 证书使用标准 TLS，单张 SM2 证书使用国密 TLS 1.3，TLCP 双证书使用 TLCP 1.1。客户端按服务端选定的协议连接。浏览器的 WebRTC 媒体另由 DTLS-SRTP 保护。[RFC 8998](https://www.rfc-editor.org/rfc/rfc8998.html)

## 首版互通范围

- SIP 呼入和浏览器呼出均支持一对一、双向单声道。浏览器通过已认证的 WSS 接收来电、接听、拒接、拨号和挂机，并交换 WebRTC SDP。
- PBX 使用固定、预配置的 trunk，接入带 SDP 的初始 INVITE。SIP 默认使用 UDP，可部署双向证书认证的 TLS。中继媒体默认使用私网 RTP/AVP，可在双向认证的 TLS 上协商 SDES-SRTP。每个网关进程的 trunk 固定使用 PCMU/8000 或 PCMA/8000，配置在呼叫开始前确定。浏览器侧始终使用 ICE 和 DTLS-SRTP。[RTP 音频 profile](https://www.rfc-editor.org/rfc/rfc3551.html#section-6) · [WebRTC 音频要求](https://www.rfc-editor.org/rfc/rfc7874.html)
- 浏览器可经信令发送按键，网关在 SIP leg 上生成已协商的 RFC 4733 `telephone-event`。SIP 收到的按键经去重后通知浏览器。使用浏览器本地回铃，音频和可选的 H.264 视频转发从接通开始。早期媒体、100rel、保持和恢复、转接与公网互通各自作为后续验收项。[RFC 4733](https://www.rfc-editor.org/rfc/rfc4733.html) · [RFC 3262](https://www.rfc-editor.org/rfc/rfc3262.html)

## 模块归属

```mermaid
flowchart LR
    PBX["PBX trunk"] <-->|"SIP"| SIP["SIP leg"]
    Browser["浏览器"] <-->|"WSS 呼叫控制与 SDP"| Signal["浏览器信令"]
    SIP <--> Call["Call owner"]
    Signal <--> Call
    Call --> RTC["RTC leg"]
    PBX <-->|"RTP / RTCP"| Media["媒体桥"]
    Media <--> RTC
    RTC <-->|"ICE / DTLS-SRTP"| Browser
```

| 位置 | 复用与变更 |
| --- | --- |
| `webrtc/app/sip_gateway/` | 网关入口、trunk 路由、会话鉴权、浏览器信令、call owner、两个 leg 的适配和媒体桥。WebSocket 端点复用 CHttp。 |
| `sip/signaling`、`sip/sdp`、`sip/rtp` | 复用 UAC/UAS、会话描述、RTP/RTCP。SIP 客户端以可选的 call policy 提供并发容量和呼入接纳，内部继续使用同一个 owner-driven agent。 |
| `webrtc/common` | 复用 PeerConnection、ICE、SRTP 和音频 track。网关负责配置一条 `sendrecv` 音频 track，并通过公开 track API 处理媒体。 |

SIP 客户端负责 SDP、20 ms PCM 收发、DTMF 和外部传输回调。网关用 call policy 为同一账户启用多个对话，按 Request-URI 用户匹配 DID，再分配空闲的浏览器会话。ACK 绑定原 INVITE 事务，CANCEL 使用原事务匹配和 SIP tag，BYE 使用 Call-ID 和两端 tag。网关应用用浏览器连接代际与呼叫 ID 验证命令归属。已有 SIP 客户端保留单通默认容量和原配置结构。[SIP 客户端 API](../../sip/client/include/turbo_sip_client.h) · [SIP agent 接口](../../sip/signaling/include/sip-agent.h)

首版选择直接 PeerConnection，因为网关需要在一条 RTC 会话上收发音频并统一接听与挂机。现有 WHIP/WHEP 发布和订阅适合接入 RoomService/SFU 时使用，接入时由网关协调两个媒体会话的建立、失败回滚和释放。IVR 需要时作为独立的媒体参与者接入，仍由 IVR 负责语音和对话能力。RTC client、RTC server 和现有 IVR worker 的调用入口保持兼容。[PeerConnection](../../webrtc/include/turbo_peer_connection.h) · [WHIP](https://www.rfc-editor.org/rfc/rfc9725.html) · [IVR 架构](../../webrtc/app/ivr/README.md)

## 客服来电

默认来电需要空闲的直连浏览器才能响铃。客服场景需要客户先听菜单，再等待人工。
网关可选用每个通话槽的独立客户身份加入 RoomService 的受控房间，沿用
[VoiceXML 退出码和 ACD 策略](../../webrtc/docs/ivr-worker-architecture-zh.md#rtc-客服转人工)。
这样网页与电话客户共享队列顺序、邀约时限和坐席状态。若由网关另建队列，两套预占会争用同一坐席。
代价是每个来电需要访问 RoomService，并占用相应的 SFU 会话与 Worker 容量。

1. 按现有来源、DID 和容量策略接收 INVITE。网关使用槽位令牌申请客户身份和提示音收听授权。
   每条客服腿保存加入响应中的 `participant.call_generation` 和 `participant.interaction_id`。
   后续控制命令及关闭重试均携带原值。RoomService 重启后，即使槽位和数字代际复用，
   旧命令也会返回 `CCXML_CALL_STALE`。升级或回滚须排空后同步切换网关、RoomService 和浏览器页面。
   WHEP 就绪后应答 SIP。收到 ACK 后向 RoomService 报告连接，启动 VoiceXML。
   协商仍受网关的 30 秒上限约束。只有明确的 `CALL_PROMPT_PENDING` 才等待发布者。
2. SIP 客户端去重后的 `telephone-event` 只进入当前打开的输入窗口。网关将窗口代际与一个
   按键原子绑定。提交后等待下一个窗口，菜单未开放时的按键不会带入后续对话。
3. 转人工时关闭按键窗口。RoomService 配置了 [排队音](../../webrtc/docs/ivr-worker-architecture-zh.md#rtc-客服转人工)
   时，客户收到 `queue_audio: true`，网关保留原收听连接，将等待音送往 SIP。接听后首次
   `connecting` 响应可能尚无授权。取得新发布令牌后才确认原授权已撤销，排空收听回调并清空
   送往 SIP 的提示音缓冲。默认关闭排队音时，进入队列即可释放原连接。
   使用当前邀约专属的 WHIP 和单源 WHEP 连接坐席。网关先发布静音，收到坐席音频包后确认收听。
   双端就绪后才转发客户语音。通话使用 8 kHz 单声道 PCM、20 ms 帧和原有双向缓冲，
   每方向最多八帧，超龄或满载按网关策略记录丢帧。RTC 侧使用 Opus。
4. SIP owner 只推进信令、媒体和本地事件。每条客服腿的控制线程串行执行有超时的请求。
   发布线程只借用当次呼叫和 WHIP，退出时先停发并等待线程结束。取消、任一端挂断或控制失败
   都进入同一关闭流程。只有得到本代已撤销的确认才省略重复的远端 DELETE，仍须释放本地连接。
   未能确认撤销时报告失败，走原传输清理路径。收到 `CALL_MEDIA_CLOSE_PENDING` 时允许在有界
   窗口内查询同一代的关闭结果。启用话单时首次挂机也可能等待落盘。网关以原通话的两个字段
   查询关闭结果，收到 `CCXML_CALL_FAILED` 时报告关闭失败。旧代际不能结束新通话。

网关只持有客户令牌。坐席用自己的 `room.call.agent` 和对应的 `room.skill.<技能>` 签名权限登录 Voice desk。SIP 来显、号码、
按键和授权内容不会转发到直连浏览器。请为每个槽位配置独立 ID，并在两端 Worker ACL 中列出
网页和电话客户的 ID。令牌失效会结束控制流程，部署需安排过期前排空和轮换。
重编使用 `gateway_config` 的调用方，默认将 `desk` 清零。启用和回滚步骤见
[客服配置](../../webrtc/app/sip_gateway/README.md#route-incoming-calls-to-voicexml-and-a-browser-agent)。
当前只覆盖入站音频，坐席外呼、跨进程恢复和生产 PBX 联调另行验收。

### 来电人和槽位

同一个 `call-42` 可以先后接待不同的人。网关负责 SIP 对话、槽位和媒体，RoomService
负责本代通话、ACD 配对和可选的[客户档案与通话记录](../../webrtc/docs/ivr-worker-architecture-zh.md#客户匹配与通话记录)。
用号码作队列成员 ID 会混淆匿名、共享号码和同时来电。把客户目录复制进网关还会使
RTC 和 SIP 查询使用不同的数据，增加敏感资料的存放地点。

选择在通过中继和 DID 准入后的 INCOMING 回调内读取原有来显接口。仅当
`TURBOMEDIA_SIP_GATEWAY_DESK_CALLER_LOOKUP=1` 时，网关才为本次控制线程复制有界的号码。
遵守原有隐私限制和受信中继策略。隐藏、空值或不符合号码格式的 URI 传空字符串。
网关不发显示名和原始 SIP 头。号码只用于单次加入时匹配，SIP 通话不使用槽位 ID 查找 RTC 档案。
同一个槽位的第二通来电取得新的通话代际、邀约和记录 ID。旧的接听和挂机操作均失效。

网关、RoomService 和签发端按[启用说明](../../webrtc/app/sip_gateway/README.md#optional-caller-matching)
一起部署。独立签发 `room.call.sip` 和 `room.customer.read`，禁止在普通客户令牌中加入这两项。
号码匹配无法证明持号人的身份，坐席需另行核验，业务方也不能据此授权账户操作。

## 直连呼叫与协商

两种方向均由浏览器发起 RTC SDP offer。呼入时放在接听请求中，呼出时放在拨号请求中。网关分别生成 RTC answer 和 SIP SDP。每条 leg 协商自己的地址、方向、编解码、payload type 和 RTCP 模式。首版使用包含已收集候选的初始 SDP，候选收集有独立截止时间。Trickle ICE 可沿用同一浏览器信令，后续按 ICE generation 加入。[SIP SDP Offer/Answer](https://www.rfc-editor.org/rfc/rfc3264.html) · [WebRTC JSEP](https://www.rfc-editor.org/rfc/rfc9429.html) · [Trickle ICE](https://www.rfc-editor.org/rfc/rfc8838.html)

| 方向 | 建立流程 |
| --- | --- |
| PBX → 浏览器 | 网关收到 INVITE 后回 100。绑定目标用户并通知来电，客户端开始响铃后回 180。用户接受，RTC SDP 与 DTLS-SRTP 就绪且 SIP RTP 端口已预留后，发送带 SIP SDP answer 的 200。收到 ACK 后开放媒体桥。 |
| 浏览器 → PBX | 校验拨号目标并预留媒体。RTC SDP 与 DTLS-SRTP 就绪后，网关发送带 SIP SDP offer 的 INVITE。1xx 更新呼叫进度。收到 2xx 后及时发送 ACK，通过 SIP SDP 校验后开放媒体桥。 |

网关生成 `call_id`。浏览器信令验证 Origin、共享操作令牌和连接代际，呼叫 owner 依据浏览器会话和 `call_id` 校验命令归属。SIP agent 以事务键匹配重传，以 Call-ID 和两端 tag 区分对话。接听归属由 call owner 一次性提交。独立账户、租户及请求级去重属于后续可扩展的信令能力。

| 事件 | 网关行为 |
| --- | --- |
| 呼入 INVITE 未发最终响应时收到匹配 CANCEL | 回复 CANCEL 200 和原 INVITE 487，并撤销来电与 RTC 准备。已经发出的 INVITE 2xx 继续走 ACK 或事务结束流程，CANCEL 不撤销已接通对话。 |
| 浏览器取消尚未完成的呼出 | 首个临时响应前记录取消意图，收到临时响应后再发送 CANCEL。如果 2xx 先到或随后到达，ACK 后立即 BYE。每个分叉产生的 2xx 都要 ACK，非选中的对话发送 BYE。 |
| 浏览器重复请求或 SIP 重传 | 返回相同呼叫结果或重发已缓存的协议响应。一次呼叫只有一个媒体桥，一次接听只有一个选中的对话。 |
| 已建立后收到 BYE 或浏览器挂机 | SIP BYE 及时应答。浏览器发起结束时由网关发 BYE。关闭桥接后收到的事务重传仍按 SIP agent 生命周期处理。 |
| 等待接听、RTC 建链或 ACK 超时 | 停止媒体，按当前 SIP 事务状态选择最终响应、CANCEL 或 BYE。已发 2xx 的 SIP UAS 等待 ACK 或事务超时后再发 BYE。 |
| 无匹配编解码、路由失败或容量不足 | 入站应答按配置选择含语音 codec 的音频节，`telephone-event` 随该节协商。没有共同语音 codec 时返回 488。无 DID、无空闲浏览器或容量不足分别返回 404、480 或 503。对呼出 2xx 中的不可用 SDP，先 ACK 再 BYE。 |

首版将 180 和 183 用于呼叫进度通知，在最终响应校验后应用媒体配置。早期媒体扩展需要用 early dialog 的 To tag 绑定 183 中的 SDP，并以兼容的最终响应提交媒体配置。100rel 与 PRACK 需要各自验证。现有通话上的不支持 re-INVITE 返回相应失败响应，已提交的媒体配置继续有效。[SIP 事务和对话](https://www.rfc-editor.org/rfc/rfc3261.html) · [SIP 2xx 事务处理](https://www.rfc-editor.org/rfc/rfc6026.html) · [SIP Offer/Answer 用法](https://www.rfc-editor.org/rfc/rfc6337.html)

### B2BUA 呼叫进度与来显

呼叫 owner 决定每条腿可呈现的进度。RTC 媒体尚未就绪时，浏览器可根据拨号状态播放本地等待音。SIP 腿报告振铃且没有可播放的早期媒体时，主叫侧可播放回铃。支持早期媒体后，网关通过已验证的临时 SDP 接入对端公告或回铃，并在收到可播放的早期音频时切换音源。最终响应、取消、失败和挂断结束对应的等待状态。验收应测量 RTC 建链、SIP INVITE 至最终响应及首个媒体包的时间。[SIP 早期媒体与回铃](https://www.rfc-editor.org/rfc/rfc3960.html)

来电显示在初始 INVITE 进入呼入事件时解析。SIP 客户端在回调内提供借用的号码和姓名，网关仅向分配给该呼叫的浏览器序列化。受信任的 SIP/TLS 中继可提供 P-Asserted-Identity。匿名和身份隐私请求只产生隐藏标记。模拟线路的挂机 FSK 来显由 PBX 或 ATA 按线路 profile 解码并映射为 SIP 身份。反方向的模拟来显由线路终端按振铃时序重新编码。[SIP 隐私](https://www.rfc-editor.org/rfc/rfc3323.html) · [可信身份](https://www.rfc-editor.org/rfc/rfc3325.html) · [ETSI 挂机数据传输](https://www.etsi.org/deliver/etsi_EN/300600_300699/30065901/01.03.01_60/en_30065901v010301p.pdf)

## 媒体桥

每条 leg 自行终结音频 RTP、RTCP 和协商的反馈，解码后通过有界 PCM 缓冲交接媒体。RTC 侧按 PCMU、Opus、PCMA 的顺序协商，既有浏览器的优先级保持兼容。两端均使用 G.711 时，PCMU 与 PCMA 可通过相同的 8 kHz 单声道 PCM 格式交接。每方向保留一帧 20 ms 的待发送媒体，包含 160 个有符号 16 位样本。两端的 RTP payload type、编码器和解码器由各自的 leg 持有，通话建立后沿用已协商的配置。[音频 codec API](../../media/codec/include/turbo_codec.h)

协商到 Opus 时，RTC 解码回调将 48 kHz 单声道 PCM 下采样成 8 kHz 并拆成每帧 160 个样本。RTC owner 将反向的 SIP PCM 上采样，每次向 RTC track 提交 960 个样本。两侧的 20 ms 帧对应各自的 RTP 时钟。每个方向最多保留八帧，帧超过 160 ms 后过期，丢弃计入统计。两路重采样状态由各自的调用方独占，销毁 peer 并排空回调后释放。网关复用仓库已有的 FFmpeg `libswresample`，SIP 和 RTC 公共 API 保持原有契约。[Opus RTP](https://www.rfc-editor.org/rfc/rfc7587.html) · [libswresample](https://www.ffmpeg.org/doxygen/8.1/group__lswr.html)

DTMF 独立于语音重采样，按 SIP SDP 中 `telephone-event` 的 PT 和时钟发送，重复尾包只产生一次浏览器事件。[DTMF RTP](https://www.rfc-editor.org/rfc/rfc4733.html)

接通后的 FSK 数据需要按终端协议协商媒体路径。可在双方明确支持的 G.711 数据模式上验证波形透传，或在已知协议边界做解调与重调制。验收使用实际目标设备验证同步、数据完整性和回退行为，覆盖丢包和抖动。电话事件的数字去重与号码隐私规则分别属于各自的信令路径。[RFC 4734 数据设备事件](https://www.rfc-editor.org/rfc/rfc4734.html)

### H.264 视频

网关为已启用视频的通话增加一条双向 H.264/90000 轨道。首个 profile 采用 Constrained Baseline Level 3.1、`packetization-mode=1` 和带内 SPS/PPS。浏览器应用选择匹配的 H.264 codec。纯语音 offer 仍走现有通话路径。请求视频的呼叫要求两个 leg 都接受该 profile。SIP 呼入协商失败返回 488，呼出在收到不可用的 2xx 后完成 ACK 和 BYE。[H.264 RTP](https://www.rfc-editor.org/rfc/rfc6184.html#section-8.2) · [WebRTC H.264 互通](https://www.rfc-editor.org/rfc/rfc7742.html#section-6.2)

SIP client 继续拥有 SIP 事务及 offer/answer。网关用可选的视频回调配置一条 `m=video` 并提交协商结果，音频配置结构与事务 API 继续服务现有调用方。SIP 侧由 call owner 预留独立视频 RTP/RTCP 端口对，检查协商地址和包来源，发送周期性 RTCP 报告。RTC 侧复用已有视频 track、SRTP 与 RTCP。接通后收到首个浏览器视频包时发送一次 PLI。若持续收到视频，至少一秒后再请求一次，以覆盖 PBX 两条媒体 leg 就绪时间的差异。待发送队列在 200 ms 有效期内优先保留完整的 IDR 帧。两侧分别终结 RTCP，SIP 编码器使用带内关键帧恢复画面。每条 leg 用自己的 PT、SSRC 和序号发包，保留视频 RTP 时间戳与 marker。首版选用相同 profile 的 RTP 负载转发，后续可增加解包重打包以支持更多 packetization mode。跨 codec 转码需要另外确定 CPU、延迟和容量预算。

每个方向只接收一个 SSRC，按 RTP 序号和 marker 提交完整 access unit。接收回调在返回前复制 RTP 数据，每个方向最多保留一个待发送帧、一个正在发送帧和一个正在接收帧。每帧最多 64 个包，每包最多 1400 字节。已满、超龄或遇到序号缺口时丢弃对应视频帧并计数。发送方只在交接锁外调用网络与轨道接口。通话结束先停止媒体准入，等待 RTC owner 退出并排空回调，再回收视频缓冲。配置 `TURBOMEDIA_SIP_GATEWAY_VIDEO=1` 时每个通话槽预留两个媒体端口对。回滚时排空呼叫后关闭视频配置，恢复每槽两个音频端口。

## 所有权、关闭与部署

- Call owner 串行处理 SIP 消息、事务计时器和呼叫决策。RTC SDP、poll 和 peer 销毁在固定 RTC 控制 owner 上串行执行。RTC answer 的接口可能等待 ICE 收集，应与 SIP 定时器及已接通通话的媒体进度隔离。回调只在返回前使用借用数据，将有界的拥有型事件交回 owner。网络 I/O 延续 CNet 和 PeerConnection 的既有 progress owner。[RTC 回调和关闭契约](../../webrtc/include/turbo_peer_connection.h) · [当前 answer 实现](../../webrtc/common/media/turbo_peer_connection.c#L1321)
- 为呼叫、未接听邀请、RTP 端口、SDP 字节数和媒体队列分别设硬上限。各方向缓冲按音频时长加字节数设限。媒体满时显式丢弃过期帧并增加计数，信令终态走保留的控制容量。达到容量上限时拒绝新呼叫。用媒体停顿和饱和测试定出容量与告警阈值。
- 结束时先撤销桥接的媒体准入，再释放未消费的数据并排空已受理的回调。等两个 leg 确认关闭后回收端口与资源。仍负责 SIP 重传的最小事务记录按标准时限保留。迟到事件携带旧 generation 时仅释放自己的资源。首版若绑定的浏览器信令连接断开，网关按当前状态撤销邀请或结束呼叫。网关关闭时先停止接新呼叫，按期限结束存量呼叫后再销毁监听器和 peer。
- 入站以预配置 trunk 和获准的 DID 做路由。出站按配置只允许一个拨号目标，允许的并发呼叫数由进程配置。SIP SDP 媒体地址及接收来源受 trunk 地址和端口约束。私网 RTP 使用独立受控网络或 VPN，浏览器使用 WSS 和 DTLS-SRTP。部署时监控呼叫建立结果、关闭原因、端口和队列占用。
- 网关可通过进程环境配置一个 UDP TURN 服务。每条 RTC leg 使用 PeerConnection 的现有 ICE 配置收集 relay 候选。浏览器端的 TURN 由浏览器应用单独配置。信令使用包含完整 ICE 候选的初始 SDP。
- 使用包含 GmSSL GREASE 和 ALPN 修复的 SaltsCNet SDK 时，Chrome 已通过网关内置 WSS 验证。旧 SDK 可以使用同机反向代理终结 WSS，将 `/call` 转发到网关回环监听器并保留 WebSocket Upgrade 和原始 Origin。浏览器媒体由网关终结 DTLS-SRTP。

### 安全 SIP trunk

SIP/TLS 由 CNet 和 Salts Crypto 驱动，网关占用一个出站和最多四个入站连接。双方都验证证书链，网关在交付 SIP 前校验 PBX 叶证书指纹。出站连接另校验部署配置的身份名称。每条连接在 4096 字节缓冲区内按 `Content-Length` 组装消息，消费后的缓冲可装配同一 TLS 分段中的下一条消息。挂起的 SIP 响应以 CNet 的连接世代为路由标识，连接关闭后旧响应返回传输错误。这样沿用现有 SIP 事务和计时器，并保持 TLS 连接的归属在网关的 I/O owner。Sofia 的入站和出站可各自建立连接，网关无需依赖同一条出站 TLS 连接承载所有对话。[RFC 3261 §18](https://www.rfc-editor.org/rfc/rfc3261.html#section-18) · [RFC 5630](https://www.rfc-editor.org/rfc/rfc5630.html)

直接连接且已认证的 PBX 可使用 `TURBOMEDIA_SIP_GATEWAY_TRUNK_SRTP=sdes`。首版选用 FreeSWITCH 支持的 `AES_CM_128_HMAC_SHA1_80`，通过现有 mTLS 连接交换每条媒体、每个发送方向各自的密钥。每条 SIP 媒体复用 `webrtc/common` 的 libsrtp 封装，由网关通话 owner 在原有 RTP/RTCP 独立端口上执行保护。接收端依次检查端点、已认证的 SSRC、包认证与重放窗口。媒体处理使用定长工作缓冲区，结束通话时释放加密会话。SIP client 用私有协商状态保存密钥，在会话创建和 SDP 序列化完成后清理。SIP 事务保留的报文及网关的 TLS 收发副本按各自生命周期清理。部署应关闭 SDP 日志和 SIP tracing。[RFC 4568 §8](https://www.rfc-editor.org/rfc/rfc4568.html#section-8)

SDES 依赖 PBX 对信令和密钥的保护。对于支持媒体端独立握手的 PBX，DTLS-SRTP 是后续选项，需要为每个媒体端点部署 DTLS 身份并增加 SDP fingerprint、setup 和握手状态。当前 SDES 仅接收单个 inline key，使用默认生命周期，协商拒绝 MKI、额外 SDES 参数及明文媒体。浏览器继续独立协商 DTLS-SRTP。[RFC 5764](https://www.rfc-editor.org/rfc/rfc5764.html)

本地 FreeSWITCH 1.11.0 已通过 TLS 1.2 和 TLS 1.3 双向证书认证、SIP 呼入呼出、H.264、音频、DTMF 和挂断。TLS 1.3 验证使用包含 GmSSL 票据容量修复的 SDK，网关版本未固定时也协商到 TLS 1.3。独立 TLS 客户端拆分和合并 OPTIONS 报文后接收到对应应答，同一 CA 签发但指纹不同的证书被拒绝。专用 Sofia profile 使用 `rtp_secure_media=mandatory:AES_CM_128_HMAC_SHA1_80` 验证中继媒体加密。[FreeSWITCH Sofia profiles](https://developer.signalwire.com/freeswitch/users-and-endpoints/sip-profiles/) · [FreeSWITCH channel variables](https://developer.signalwire.com/freeswitch/reference/channel-variables/)

安全 trunk 由部署显式启用。要求 TLS 或 SRTP 的呼叫在相应协商失败时结束。回滚时先停止新路由并排空现有呼叫，再通过部署配置恢复原私网 trunk。

## 实施与验收

| 阶段 | 验收条件 |
| --- | --- |
| 单通互通 | 本地已用 Chrome 和独立 UDP TURN 服务验证两端 relay 候选。通过独立 FreeSWITCH 1.11.0 验证 SIP 呼入、呼出、双向音视频、DTMF 和挂断后的通道释放。跨生产网络的 TURN 路径仍待部署验收。 |
| 多呼叫服务 | 单入口 SIP agent 共享事务表。自动化用两路并发通话检查跨会话命令拒绝、CANCEL 匹配、端口复用和一通结束后的另一通媒体。面向部署的验收再覆盖 INVITE 重传、CANCEL 与 200 竞争、重复和分叉 2xx、丢失 ACK、ICE 失败和关闭排空。 |
| 媒体与背压 | 验证 PT 映射、序号和时间戳回绕、丢包重排、DTMF 尾包去重、排队延迟和容量拒绝。用 TinyTest 覆盖状态机和媒体边界，另用 PBX 与实际浏览器验证端到端互通。 |
| PCMA trunk | 现有原生回归覆盖 SIP PCMA 与 RTC Opus／PCMA 双向音频、DTMF 和 BYE，以及只匹配到 `telephone-event` 时返回 488。独立 SIP 测试端使用静态 PT 8 应答，实测网关发出的 RTP 载荷为 160 字节，相邻包时间戳增加 160。按 PBX profile 单独启用 `pcma`，回滚时排空呼叫并恢复 `pcmu`。 |

**HIGH** FreeSWITCH 仍需验证多路呼叫的 ACK、CANCEL 与终止行为。**MED** 若后续选择直接转发同 codec 的 RTP 负载，需要独立验证 PT 和时钟映射、回绕与包重排。分阶段启用独立 trunk 和浏览器路由，回滚时停止新路由并排空网关呼叫，再撤下进程。现有 RTC、SIP 客户端和 IVR 部署可以独立升级。
