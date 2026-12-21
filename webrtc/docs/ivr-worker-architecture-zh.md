# RTC 的 XML 工作流架构

## 目标与现状

IVR、会议和其他音视频服务共用 TurboSCXML 的运行时。每条进入 XML 控制入口的逻辑通话腿，
在接听和开放业务媒体之前，必须绑定到一个活跃的 CCXML 会话。该会话拥有接听、拒绝、呼出、
桥接和挂机的决策权，也可以在同一条通话腿上启动 VoiceXML 对话。SCXML 管理服务级流程，
例如会议预约、客服排队和录制策略，并通过受限的操作接口请求通话控制或房间操作。

当前 TurboSCXML 已提供 CCXML、VoiceXML 和 Dialog Manager。TurboMedia 已提供房间与订阅 API、
SFU 录制和 Worker 媒体控制通道。RoomService 可把 Worker 的播放终态交给 VoiceXML，并将指定的
菜单结果转给 RTC 坐席。SIP Gateway 默认向浏览器直派来电，也可按 DID 所属网关启用[同一客服队列](../app/sip_gateway/README.md#route-incoming-calls-to-voicexml-and-a-browser-agent)。 [房间公开 API](../include/turbo_room_service.h) · [SIP 来电处理](../app/sip_gateway/gateway.c) · [Worker 事件接口](../app/room_service/src/ivr_control_adapter.h)

## 控制边界

首个部署把工作流宿主组合进 RoomService 应用。宿主链接 TurboSCXML SDK，持有脚本文档、
会话和适配器。RoomService 房间聚合、SFU、SIP Gateway 和 IVR Worker 各自掌握实际资源状态。
SIP Gateway 与 SFU 的信令、媒体协商及传输继续由现有协议实现执行。

| 语言 | 脚本负责的决策 | 接入现有运行时的方式 |
| --- | --- | --- |
| CCXML | 接听、拒绝、拨号、会话桥接、会议成员加入和退出、挂断 | `turbo_ccxml` 执行呼叫流程。`ccxml_telephony_adapter_v1` 把操作映射到 RTC 接入及 RoomService |
| VoiceXML | 提示音、DTMF 菜单、输入超时、重试、返回对话结果 | `turbo_voicexml_dialog_manager` 负责对话生命周期，通过 `upstream` 转发通话操作。CMeta profile 的 prompt 和 collect provider 接入 Worker |
| SCXML | 服务状态、定时器、告警升级、排队、选择录制或媒体订阅策略 | 通过 TurboSCXML 的 typed action 和事件接口接入应用资源。涉及同一条通话腿的接听、桥接与挂机决策由其 CCXML 会话处理 |

TurboSCXML 的接口依据是同级仓库的 `include/ccxml/ccxml.h`、`include/voicexml/dialog_manager.h`、
`include/voicexml/cmeta.h` 和 `include/scxml/provider.h`。脚本能力按当前 SDK profile 和已接通的 provider
逐项声明。 [CCXML 1.0](https://www.w3.org/TR/ccxml/) · [VoiceXML 2.0](https://www.w3.org/TR/voicexml20/) · [SCXML 1.0](https://www.w3.org/TR/scxml/)

```mermaid
flowchart LR
  Endpoint[浏览器 / RTC 设备 / SIP 客户端]
  Edge[RTC 信令 / SIP Gateway]
  Host[RoomService 应用中的 XML 工作流宿主]
  Room[RoomService 房间与订阅管理]
  SFU[SFU 音视频转发与录制]
  Worker[IVR Worker]

  Endpoint <-->|呼叫信令| Edge
  Edge <-->|呼入 / 呼叫命令 / 实际结果| Host
  Host <-->|房间操作 / 结果| Room
  Room <-->|房间与媒体操作| SFU
  Room <-->|内部 CHTTP WebSocket| Worker
  Endpoint <-->|RTC 媒体或经网关转换的 SIP 媒体| SFU
  Worker <-->|WHEP 输入 / WHIP 输出| SFU
```

## 呼叫与会议模型

| 状态或标识 | 所有者 | 集成规则 |
| --- | --- | --- |
| CCXML 会话与 `connectionid` | 工作流宿主 | 一条逻辑通话腿同时只归一个 CCXML 会话。一次转接、双人呼叫或会议可以有多条腿。会议专用入口把成员直接交给该会议的控制会话 |
| SIP 对话、RTC 会话、传输代际 | SIP Gateway 或 RTC 接入 | 接入层分配 `call_id` 和 `call_generation`。一条 RTC 腿可以持有一对 WHIP/WHEP 资源。ICE 重启和轨道更新沿用同一条腿 |
| `conferenceid`、`room_id`、成员与授权订阅 | 工作流宿主拥有会议标识，RoomService 拥有房间聚合 | 宿主保存会议标识与实际房间的映射。SFU 执行经过授权的轨道发布、订阅和录制 |

### 浏览器 Mesh 会议

带宽受限的部署可使用独立的 Mesh 信令房间，首版支持最多 4 位浏览器成员。Signaling Server 用现有签名令牌
接纳成员，并在同一房间内转发 SDP。每个浏览器为其他成员分别建立 WebRTC 连接，按双方的 peer ID 顺序选定
一端发 offer。双方一次性交换含 ICE 候选的 SDP。退出或离线时，信令连接的关闭会通知其他成员释放对应连接。
每次签发邀请使用独立的 peer ID，使离会后重新加入的连接使用新的身份。

浏览器持有本地采集轨及每条连接。离会或信令断开时停止采集并释放连接，还会丢弃已退出连接的异步协商结果。
信令房间上限由 `[limits].max_peers` 执行，页面有相同的 4 人上限。直连时信令服务器只承担控制流量。
配置 TURN 后，使用中继的连接会消耗 TURN 所在服务器的媒体带宽。4 人会议中，每个终端最多上传 3 份媒体。

Mesh 目前由独立信令房间管理。需要 CCXML 入会策略、SIP 混音、服务端录制或集中订阅控制的会议走 SFU。
部署按会议入口分流，回滚时将后续会议切回 SFU 入口。进行中的通话按入会时的拓扑结束。
Mesh 示例与验证步骤 (`remote/call-center/README.md#browser-mesh-conference`)
| `dialogid`、输入窗口与媒体状态 | Dialog Manager 拥有对话，IVR Worker 拥有媒体执行 | 宿主将脚本会话标识映射为内部协议的 `provider_session_id`，沿用 `dialog_id`、`operation_generation` 和 `input_generation` 校验回传 |

入口由服务端按已认证的租户、号码或 RTC 服务路由选择脚本和权限。每次呼入先获得稳定的
接入请求标识，重传或重试只绑定一次。IVR 统一通过受控入口。对于受 XML 控制的路由，接入层只有在绑定成功且
CCXML 决定接听后才发放业务媒体授权。RTC 使用限定到房间、参与者、方向、资源角色和通话代际的
短期授权。SIP Gateway 按已认证的 trunk 和呼叫绑定执行接听与媒体桥接。
RoomService 和 SFU 校验受控房间的授权及当前绑定。直连媒体 URL 也执行该检查。会议 PIN 或主持人
批准等流程在私有对话媒体范围内执行，批准前仅开放该成员与对话之间的媒体。

## 从脚本到实际操作

```mermaid
sequenceDiagram
  participant E as RTC 接入或 SIP Gateway
  participant C as CCXML 会话
  participant V as VoiceXML Dialog Manager
  participant R as RoomService
  participant W as IVR Worker

  E->>C: 绑定通话腿并派发 connection.alerting
  alt 脚本接听且媒体建立成功
    C->>E: 提交 accept
    E-->>C: connection.connected
    C->>V: dialogstart 指定 connectionid
    V->>R: 打开媒体并请求播放、收键
    R->>W: 媒体命令
    W-->>R: 播放结果、DTMF 或媒体错误
    R-->>V: 投递到当前对话及操作代际
    V-->>C: dialog.exit 携带对话结果
    C->>R: 执行会议加入或下一条呼叫操作
  else 脚本拒绝
    C->>E: 提交 reject
    E-->>C: 返回已确认的呼叫终态
  else 接听期间取消或失败
    C->>E: 提交 accept
    E-->>C: 返回已确认的失败或终止
  end
```

| 脚本操作 | 实际执行及完成条件 |
| --- | --- |
| CCXML `accept`、`reject`、`createcall`、`disconnect` | 通话适配器调用对应 SIP 或 RTC 接入操作。实际接听、拒绝、拨号失败或挂断由协议所有者确认后投递给 CCXML |
| CCXML `createconference`、`join`、`unjoin`、`destroyconference` | 将会议映射为 RoomService 房间，将连接之间的桥接映射为经授权的媒体路由。等相关成员变更、SFU 路由及对话分离确认后再通知脚本完成 |
| VoiceXML 播放与收键 | 使用 Dialog Manager 的现有 provider 接口。首版把预录音频资源解析为经过校验的媒体资源 ID，由 Worker 解码并编码为 WebRTC 音频。收键进入当前输入窗口并带回输入代际。VoiceXML 处理语法匹配、`noinput` 和 `nomatch` |
| SCXML 订阅、静音、录制请求 | 注册有明确参数和权限的操作，调用 RoomService 现有接口。脚本接收实际路由或录制状态，录制结果只返回标识和状态 |

CCXML 的 `prepare_*` 只校验、复制借用参数并预留执行槽位。提交 effect ticket 才发布请求，丢弃
ticket 归还槽位。接纳结果表示执行器已接单。由协议、RoomService 或媒体资源所有者确认终态后，
宿主再串行调用 `ccxml_session_dispatch` 或对应的 VoiceXML completion API。每个请求绑定
操作 ID、资源代际和截止时间。重复结果只重放已有结论。已过期或属于旧代际的结果无法推进当前
脚本。超时后若实际操作仍可能成功，执行器须查询并撤销已失效的变更，再释放对应资源。

浏览器和 RTC 设备的按键通过绑定至通话腿的受控接口投递。SIP Gateway 将协商得到的
RFC 4733 按键映射到同一个收键接口。若使用 Worker 已有的 WHEP `telephone-event` 路径，
则为该通话腿选择这一条输入来源，确保同一个按键只在当前输入窗口提交一次。 [RFC 4733](https://www.rfc-editor.org/rfc/rfc4733.html)

CHTTP H1 WebSocket 的 Worker 通道继续承载带类型的媒体命令、结果、事件及 worker health/lease。
音视频帧及录制文件由媒体执行器拥有。独立 SIP Gateway 通过应用层内部控制通道发布呼入和实际
结果，接收接听、拒绝及挂机命令，并把 SIP 音频接入 SFU。将该通道单独认证并限定到网关自己的
通话腿。 [Worker 控制协议](../../docs/design/ivr-chttp-h1-websocket-control-channel.md) · [SIP 网关设计](../../docs/design/sip-rtc-gateway.md)

## 三条服务流程

| 服务 | 工作流与媒体 |
| --- | --- |
| IVR 转人工 | CCXML 接听，VoiceXML 播放菜单并收键。对话退出后，CCXML 拨打坐席并在接通后桥接两条腿。失败或取消按 CCXML 分支处理 |
| SIP 和 WebRTC 混合会议 | 同一会议 CCXML 会话接管来自配置入口的多条腿。可在每条腿的私有 VoiceXML 对话验证 PIN。通过后退出对话，再加入会议。WebRTC 接收授权的音视频轨。只有一条接收轨的 SIP 端需要明确启用混音能力后才可加入多方语音会议 |
| 视频协助及录制 | SCXML 把告警转换为一次服务请求，CCXML 控制专家和设备两条腿的接入，RoomService 授权摄像头及屏幕轨订阅。SCXML 在满足配置的录制条件后发出请求，并等录制结果再推进服务状态。此类会话可以只运行 CCXML 与 SCXML |

## 生命周期与错误处理

- 工作流宿主串行推进每个会话及其 Dialog Manager。接入、RoomService 和 Worker 的回调是多个
  生产者，只复制受限大小的描述符和值到宿主队列。接纳后由宿主释放副本。
  RoomService、网关和 SFU 仍由各自的 owner 推进实际 I/O。
- 部署配置给出活跃与待接通会话数、每会话腿数和对话数、最大事件字节数、队列槽位和在途操作
  的上限。接纳操作时为其完成预留可消费的位置。新入站在配额满时返回明确的容量错误。
  已接纳的终态应保留到宿主确认接收，过期则走资源回收。用峰值事件率、最长消费者停顿和最大
  在途批次核算内存预算，再用饱和测试验证。记录队列水位、过期或过旧的结果和回收失败。
- 远端挂机、接听前取消与确认失联均由接入 owner 报告。瞬时传输故障可由媒体端重连。
  确认终止时只结束收到该事件的通话腿，停止其对话，撤销媒体授权，清理该腿的媒体路由。
  仍有成员的会议随其控制会话继续运行。
- 发布脚本前验证文档 profile 和适配器能力。宿主为活跃会话保留已选择的文档和 provider。
  文档更新只对新会话生效。脚本的外部文档和音频来源由租户策略授权，脚本动作只调用已注册能力。
- 停止时先拒绝新呼叫并停止发新命令，完成或取消在途操作，再释放对话、通话和媒体资源。
  等待最后的回调退出后释放 provider 和文档作用域。首版承诺进程存活期间的结果去重。宿主失效后
  由资源 owner 按工作流绑定的有效期收回受控通话和媒体。恢复后建立新会话，旧代际的消息失效。

## 两个仓库的改动

| 仓库 | 首轮重构 |
| --- | --- |
| TurboSCXML | 保持解析器、运行时和现有 adapter ABI。补齐现有测试中的组合场景，验证多腿事件关联、Dialog Manager 的启动和关闭，以及 CMeta 媒体结果驱动 VoiceXML 的行为。实施中发现可复用的运行时缺口时，再在该仓库修改相关公开契约 |
| TurboMedia | 在 RoomService 应用层组合宿主并引入匹配版本 SDK。两类接入器共享逻辑通话绑定，分别复用 RTC 和 SIP 协议实现。把宿主接到 RoomService 现有房间、订阅、录制 API，并注册 IVR 控制适配器的 result/event/recovery observer |
| TurboMedia IVR Worker | 把播放命令定义为预录音频资源及其完成和取消协议，接入现有 WHIP 输出。收键沿用 Worker 输入窗口。RoomService 和 Worker 一起部署更新后的媒体协议，未知 schema 直接返回明确错误 |

宿主内组合减少了首次接入路径的网络往返和跨进程状态同步，代价是 RoomService 应用需要链接
脚本 SDK 并控制每轮脚本执行量。独立工作流进程可提供更强的故障隔离及独立扩缩容，代价是新增
跨进程授权、确认、重放和恢复契约。现有 Iris provider 已退役，因此首轮选择宿主内组合。
保留已有的 RoomService 到 Worker 进程边界。 [当前 IVR 控制边界](../app/ivr/README.md#production-provider-boundary)

## 迁移和验收

### 同进程链接与接入契约

Windows x64 的 `rtc-xml` preset 将 TurboSCXML 的 Dialog Manager SDK、CCXML 和真实
RoomService 房间聚合链接到同一个测试进程。测试适配器模拟接入层的协议确认，覆盖脚本接听、
拒绝、挂机、CCXML transition 预留失败时的回滚，以及同一通话的 VoiceXML 退出事件回到 CCXML。
实际 RTC 信令、SFU 授权和 VoiceXML 提示音通过后面的联合用例验收。

TurboMedia 2.1.0 和 TurboSCXML 0.2.0 共用 CMeta 0.1.19、SaltsUtils 0.1.20、
SaltsCNet 0.1.32 和 CHttp 0.2.10。使用匹配平台的 TurboSCXML 0.2.0 SDK 时，
将下文的 `TURBOSCXML_ROOT` 指向解压后的 SDK 根目录。0.1.2 缺少 V3 菜单采集接口。
从源码构建时，检出 TurboSCXML 的 `v0.2.0`，使用 TurboMedia 所用的已发布依赖重新生成 SDK。
将 `SALTS_BASE_ROOT`、`CMETA_ROOT`、`SALTS_UTILS_ROOT`、`SALTS_CNET_ROOT` 与 `CHTTP_ROOT` 指向 TurboMedia 使用的版本，
在 TurboSCXML 根目录执行以下命令。

```powershell
slate build --preset release-mingw --tests --build-dir out/rtc-032-scxml
if ($LASTEXITCODE) { exit $LASTEXITCODE }
slate test --preset release-mingw --build-dir out/rtc-032-scxml
if ($LASTEXITCODE) { exit $LASTEXITCODE }
slate install --preset release-mingw --build-dir out/rtc-032-scxml --targets turbo_voicexml_dialog_manager turbo_voicexml_cmeta --components dev --prefix ../turbomedia/out/rtc-032-xml-sdk
```

在 TurboMedia 根目录以常规方式配置媒体及基础 SDK，再运行该 preset。RoomService 使用
`vxml_cmeta_collect_adapter_v3` 和 `vxml_cmeta_menu_collect_request_v3`，需要包含这两个类型的
TurboSCXML SDK。请在测试用的 PowerShell 进程内设置 SDK 路径，更换 SDK 时使用独立的构建目录。

```powershell
$env:TURBOSCXML_ROOT = (Resolve-Path out/rtc-032-xml-sdk).Path
$buildDir = "out/rtc-032-official"
slate test --preset rtc-xml --compiler llvm-mingw --build-dir $buildDir --targets test_rtc_ccxml_admission test_room_service_app
```

### 联合用例

RoomService 的 `rtc-xml` preset 已接入房间入站策略。用示例配置中的 `[ccxml]` 指定
`room_id` 和 `admission_file`，并启用房间控制认证。应用创建时读取并编译独立的 CCXML 文档。
建议使用绝对路径。以下文档接听被房间控制层认证的所有来电。

```xml
<ccxml xmlns="http://www.w3.org/2002/09/ccxml" version="1.0">
  <eventprocessor>
    <transition event="connection.alerting"><accept/></transition>
  </eventprocessor>
</ccxml>
```

对应房间的
`POST /api/v1/join` 在创建房间和加入参与者之前派发 `connection.alerting`。脚本提交
`accept` 后执行原有加入流程。脚本拒绝或未提交决定时返回 HTTP 403，执行失败时返回 HTTP 503。
`add_participant` 和坐席队列路由也会拒绝向该房间直接添加参与者。其他房间使用原有加入流程。

RoomService 为受控房间保留最多 64 条 CCXML 会话。每次接纳新通话时，`POST /api/v1/join`
在 `participant` 中返回正整数 `call_generation` 和 32 位小写十六进制字符串 `interaction_id`。
同一 RTC 会话重复加入会取得原值。开启来电查询时，仍在使用的 SIP 槽拒绝重复加入。
普通 `get_participant` 查询不返回通话标识。客户端仅在本通话内保存加入结果。

客户和代为控制通话的管理员在申请媒体、查询输入、提交按键、两次媒体确认、
`set_participant_session_state` 和 `remove_participant` 时都须提交这两个字段。
缺失或格式错误返回 HTTP 400 `INVALID_REQUEST`。通过鉴权后，任一字段与当前通话不匹配
返回 HTTP 409 `CCXML_CALL_STALE`。收到该错误应停止旧通话的控制请求。通话标识不能替代令牌。

第一次连接确认会向该会话派发 `connection.connected`。脚本执行 `<disconnect/>`、控制端移除成员或
确认连接关闭或失败时，RoomService 先撤销 SFU 媒体授权并关闭对应的 WHIP/WHEP 会话，再移除成员、
派发 `connection.disconnected` 并销毁 CCXML 会话。撤销失败返回 HTTP 503，重试须沿用原通话的两个字段。
Windows 验证中，ICE 检查尚未完成时，底层 SDK 可能等到检查超时才释放媒体会话。此时调用方也可能先遇到
HTTP 超时，可用同一代际重试。
仍有受控通话时关闭房间会返回 HTTP 409。连接确认目前来自 RoomService 控制接口。

### 通话绑定的 SFU 媒体授权

在目标 SFU 上把 `[media].call_bound_room_id` 设为 RoomService 的 `[ccxml].room_id`，并为 RoomService
`[sfu_auth]` 和 SFU `[auth]` 配置匹配的签发与验证密钥。SFU 的 `max_ttl_seconds` 应至少等于
RoomService 的 `ttl_seconds`。先部署 SFU 配置，再开放对应的受控入口。
房间分配给 SFU 后，持有该房间和参与者控制权限的调用方可以向 RoomService 提交以下命令。
[RoomService 配置示例](../app/room_service/config/room_service.toml.example)
[SFU 配置示例](../app/sfu_node/config/sfu_node.toml.example)

```http
POST /api/v1/commands
Content-Type: application/json
Authorization: Bearer <room-control-token>

{"type":"issue_call_media_grant","room_id":"ivr-entry","participant_id":"caller","call_generation":1,"interaction_id":"0123456789abcdef0123456789abcdef"}
```

两项通话字段均取自加入响应。签发成功后，用响应中的 `media_token` 作为分配的 SFU
上 WHIP/WHEP 的 Bearer 令牌。`expires_in` 以秒为单位，同一活跃代际可通过同一命令续签。SFU 对
POST、PATCH 和 DELETE 校验房间、参与者、权限和当前授权标识。未绑定、已撤销及上次呼叫的令牌均返回
HTTP 401。建连沿用 SFU 的单参与者单媒体会话模型。

RoomService 持有每条 CCXML 通话的代际和授权标识。SFU 的 HTTP action worker 串行更新授权、检查请求
和记录该授权创建的媒体资源。授权标识随机生成，撤销按标识删除对应媒体资源。SFU 在绑定控制令牌的
有效期和时钟偏移覆盖范围内保留撤销记录，拒绝迟到的同一绑定请求。受控通话授权期间，房间换节点及
重建 SFU 房间的控制命令返回 HTTP 409。回滚时先结束已授权的呼叫，再恢复 RoomService 与 SFU 的原配置。
授权和会话驻留内存。RoomService 异常退出后的媒体回收仍需独立的续租或故障恢复机制。

### VoiceXML 按键菜单

在 `[ccxml]` 增加 `voice_dialog_file` 后，RoomService 启动时编译这份本地文件。CCXML 在
`connection.connected` 中通过 `dialog.vxml#入口ID` 启动对话。同一文件可声明多个菜单和表单。
VoiceXML 的文档解析范围限于这份已配置的文件及其片段。每条通话持有自己的 Dialog Manager、
CCXML 变量和输入窗口，共用一份编译文档。Chttp action worker 串行处理按键、脚本进展和挂断。

```xml
<ccxml xmlns="http://www.w3.org/2002/09/ccxml" version="1.0">
  <eventprocessor>
    <transition event="connection.alerting"><accept/></transition>
    <transition event="connection.connected">
      <dialogstart src="'dialog.vxml#main'" dialogid="dialog" connectionid="event$.connectionid"/>
    </transition>
    <transition event="dialog.exit" cond="event$.values == 2"><disconnect/></transition>
  </eventprocessor>
</ccxml>
```

```xml
<vxml xmlns="http://www.w3.org/2001/vxml" version="2.1" datamodel="cmeta">
  <catch event="nomatch"><goto next="#main"/></catch>
  <menu id="main"><choice dtmf="1" next="#done"/></menu>
  <form id="done"><block><exit expr="2"/></block></form>
</vxml>
```

连接确认后，向已有的 `/api/v1/commands` 提交 `get_call_input`，携带 `room_id`、`participant_id`
及加入时取得的 `call_generation` 和 `interaction_id`。响应中的 `input_generation` 为 `0` 时，当前无输入窗口。
提交 `submit_call_dtmf` 时附带正数 `input_generation` 和一个 `digit`（`0`–`9`、`*` 或 `#`）。
两个命令均需要该房间和参与者的控制授权。按键推进菜单后可从响应读取新窗口。已失效的
通话或输入代际返回 HTTP 409。遇到请求超时可先读取当前输入窗口。

脚本可用 `nomatch` 处理未匹配的按键。`<exit/>` 或整数 `<exit expr>` 的终态交给原 CCXML 会话，
整数可通过 `event$.values` 读取。CCXML 决定挂断时走已有的媒体撤销路径。当前由信令端投递按键，
Worker RTP 收键和自动输入超时仍待接入。

### Worker 预录提示音

已接纳的 Worker 媒体对话可用 `MediaPlayCommandV1` 播放预录 WAV。Worker 从 `IVR_PROMPT_DIR`
读取资源，用现有 miniaudio 解码，通过 WHIP 发送。命令确认播放已接单，随后通过 `MediaEventV1`
报告播放完成、失败或取消。终态携带原操作代际。每个对话只持有一份正在播放的 PCM，且挂断和媒体重连
需要等待播放线程退出后才释放传输。 [Worker 配置与协议](../app/ivr/README.md#recorded-prompts)

受控房间使用 `MediaPromptOpenCommandV1` 为 Worker 建立独立的 WHIP 发布腿。控制端通过双向 TLS
发送与 SFU 发布者身份绑定的短期令牌，Worker 继续用逻辑通话及代际关联播放命令和结果。选择独立发布者
可单独撤销授权，同时保留来电者的媒体连接。复用来电者身份会让两条腿共用撤销范围。发布腿在 WHIP
连接后即可播放，输入采集仍由具备相应权限的通话腿负责。真实 SFU 联测验证了 WAV 经 WHIP 和 WHEP
到达订阅者，以及回收发布腿后接收者仍可查询且连接仍在线。

呼叫控制端先在 SFU 绑定发布者授权，再在呼叫者首次 `bind_call_media` 时携带 `prompt_grant_id`。
这个字段引用发布者授权的 32 位十六进制 `grant_id`。同一授权可以原样重试，另一个呼叫者申请同一
发布授权会收到 HTTP 409。WHEP 等待发布者的音频轨，轨道尚不可用时返回 HTTP 409。SFU 将音轨随
WHEP 应答协商，接收会话只转发该发布者的 RTP。订阅随接收会话回收，同一发布授权重新建立 WHIP 后
可以继续向原接收会话发送音频。SFU 将新发布的首帧接到原提示音轨的下一帧，保留后续帧的相对时间戳。
Worker 输入 16 kHz PCM 时，每帧 20 ms 的 Opus 音频仍按 48 kHz 的 RTP 时钟推进 960 个单位。
发布授权撤销后，SFU 要等到关联的接收授权撤销且会话回收，才允许用另一份授权复用发布者身份。

TurboSCXML 的 CMeta 菜单可用 `<prompt><audio src="welcome.wav"/></prompt>`。解释器先提交提示音，
再准备同一代际的菜单输入。选择导致对话推进时，解释器取消仍在播放的提示音，旧代际的终态无法进入新菜单。
RoomService 的菜单选择使用单键 DTMF，可选[英文语音试点](#浏览器英文语音菜单试点)在提交前由客户确认。菜单提示音显式设置 `timeout` 时，CMeta 在采集前会返回
`VXML_UNSUPPORTED_FEATURE`。

RoomService 的 `[ccxml].prompt_worker_tenant` 启用自动播报。RoomService 使用支持菜单提示音的 TurboSCXML
SDK，配置 `[sfu_auth]` 和双向 TLS 的 `[control_ws]`。Worker 的租户及房间权限须覆盖该受控房间，配置 SFU
地址和 `IVR_PROMPT_DIR` 后会上报 `prompt-publish` 能力。脚本每个 `<prompt bargein="false">` 只允许一段内容。
使用 `<audio src="welcome.wav"/>` 时，文件名从 Worker 的提示音目录解析。英文文本需要下文的实时播报配置。

呼叫者首次请求 `issue_call_media_grant` 时，RoomService 创建独立的发布授权并分配 Worker。分配和 WHIP
建立期间返回 HTTP 503 `CALL_PROMPT_PENDING`，跟随 `Retry-After` 用原通话的两个字段重试。收到 Worker
的 `rtc.ready` 后，RoomService 签发带提示音关联的呼叫者 WHEP 令牌。信令方在 WHEP 连通后提交
`connection.connected` 对应的会话状态，VoiceXML 由此发起播放。播放期间输入代际为 0。Worker 接单后继续
报告播放终态，由 RoomService 按通话、媒体操作和 VoiceXML 提示音代际匹配，再开放 DTMF 或抛出
`error.noresource`。结束通话会撤销两个 SFU 授权并关闭 Worker 媒体腿。撤销已完成但 Worker 关闭仍在进行时，
命令可以返回 HTTP 503 `CALL_MEDIA_CLOSE_PENDING`，RoomService 继续在后台清理。
Worker 满载时暂停接收新的会话，已分配的会话仍可播放和关闭。

浏览器示例使用 RoomService 的 `room.call.control` 签名权限。信令服务先创建受控房间并分配签名 SFU，
再签发绑定 `room_id` 和 `participant_id` 的短期令牌。该权限可加入已分配的提示音房间，限访客身份，
并可查询当前输入、提交按键、确认连接、签发 WHEP 授权和关闭当前通话代际。分配 SFU 与房间管理仍使用
原有的管理权限。浏览器完整收集 ICE 后提交单音频 WHEP offer，保留本地 mDNS 候选的隐私，由浏览器发起
ICE 检查并让 SFU 发现对端地址。SFU 的 ICE 候选需要从浏览器可达。 示例与启动步骤 (`remote/call-center/README.md#browser-ivr-browser_ivrhtml`)

控制 WebSocket 回调向 256 项固定容量队列复制媒体事实。每个活动通话最多保留一个命令和一个提示音代际，
呼叫命令由 HTTP 操作线程和后台提示音线程串行推进。队列满时控制适配器保留命令结果并重试交付。启动超时
结束通话，播放超时作为失败回报 VoiceXML。

#### 实时英文播报

固定菜单可以保留 WAV。内容随通话变化时，使用 Worker 进程内的
[LinnetTTS v0.3.0](https://github.com/VoxRT/LinnetTTS/releases/tag/v0.3.0) C 接口。
在播放线程逐块生成音频，省去临时文件和额外网络请求，代价是每个 Worker 需要常驻模型和为并发会话预留 CPU。
部署时核对 [weights-v2](https://github.com/VoxRT/LinnetTTS/releases/tag/weights-v2) 的 SHA256SUMS。
仅使用受信的本地文件，模型与音色路径由运维配置，呼叫方无法指定。

使用 [SDK 目录布局](../app/ivr/README.md#live-english-prompts)，设置构建进程的 `LINNET_ROOT`。
保留原有 SFU、双向 TLS 和 `IVR_PROMPT_DIR`，将运行库随 Worker 部署。提示音目录必须是已存在的绝对路径，
即使只使用文本也需要指定，可指向空目录。
下面的 PowerShell 示例假设 `$model` 指向已校验的模型目录。

```powershell
$env:IVR_LINNET_WEIGHTS = "$model/linnet-en-35m.fp16.safetensors"
$env:IVR_LINNET_TOKENIZER = "$model/tokenizer.model"
$env:IVR_LINNET_VOICE = "$model/voices/linnet-en-f1.npy"
```

三个变量全部未设置时只提供 WAV。配置不完整、当前构建未包含 Linnet 或加载失败都会阻止启动。
模型加载并准备好音色后上报 `prompt-text-en`。先按 `prompt_worker_tenant` 隔离支持语音的 Worker，
再上线文本菜单。发布腿在运行菜单前已经分配。若已选 Worker 缺少能力，RoomService 拒绝向它发送文本，
将资源失败交给 VoiceXML。回滚时先切换到 WAV 菜单，排空会话后移除三个变量并重启，可恢复普通 `rtc-xml` 构建。

```xml
<prompt bargein="false">Welcome. Press one to continue.</prompt>
```

RoomService 发送 `MediaPlayCommandV1.text`，值为 `text:Welcome. Press one to continue.`。
仅限已授权的提示音发布腿。正文最多 192 字节，必须有英文字母，其他字符只允许空格和 `.,!?'-`。
数字应先转成英文读法。暂不支持混合片段、SSML 或语音打断。

Worker 共享只读模型和已准备的音色。每个正在播放的对话复制正文，独占推理会话和重采样状态，
每次读取最多 1920 个 24 kHz 浮点样本，按 20 ms 切成单声道 S16 发送。每个会话只用一个推理线程，
并发受 Worker 会话上限约束。重连或关闭等待当前推理步骤结束并回收线程。音频超过 15 秒、合成失败或播放
超时按失败处理，先前已发送的音频无法撤回。每个操作沿用 WAV 的终态和代际检查。

在单独测试进程中，仅设置测试模型目录和构建环境。测试使用 F1 音色和 FP16 权重，
同时验证无模型的 WAV、实时合成、取消后再次播放及 WHEP 解码后的时长和有声帧。

```powershell
$env:IVR_TEST_LINNET_DIR = $model
slate build --preset rtc-xml-linnet --compiler llvm-mingw --build-dir out/rtc-xml-linnet --tests --targets sfu_node room_service ivr_worker test_ivr_whip_transport
slate test --preset rtc-xml-linnet --compiler llvm-mingw --build-dir out/rtc-xml-linnet --targets test_ivr_whip_transport turbo_media_test_ivr_worker_rejects_partial_linnet turbo_media_test_ivr_worker_rejects_unreadable_linnet
```

#### 用 LinnetTTS 离线生成菜单提示音

对固定的英文菜单，可在通话前生成 WAV，沿用现有的 Worker 资源目录和播放命令。
模型只在生成提示音的机器上运行。普通 `rtc-xml` 构建的 Worker 和三进程测试都不依赖 Rust、模型文件或网络下载。

使用 [LinnetTTS v0.3.0](https://github.com/VoxRT/LinnetTTS/releases/tag/v0.3.0)
和 [weights-v2](https://github.com/VoxRT/LinnetTTS/releases/tag/weights-v2)。
按上游文件布局将 FP16 权重、分词器和内置声音放入源码根目录的 `local/`，逐项核对发布的
`SHA256SUMS`。在该仓库的 `runtime/` 目录执行以下命令。

```powershell
cargo run --release --locked --example synth -- ../local/linnet-en-35m.fp16.safetensors ../local/tokenizer.model ../local/voices/linnet-en-f1.npy "Welcome. Press one to continue." ../local/welcome.wav
```

确认内容和时长后，将生成的 `welcome.wav` 放入 Worker 的 `IVR_PROMPT_DIR`。沿用上文的 CCXML，
将 VoiceXML 的 `main` 菜单替换为以下内容。播放结束后按 1 进入 `done`，由 CCXML 收到退出值 2 后挂断。

```xml
<menu id="main">
  <prompt bargein="false"><audio src="welcome.wav"/></prompt>
  <choice dtmf="1" next="#done"/>
</menu>
```

#### 三进程回归

[菜单录音](../app/room_service/tests/fixtures/linnet-menu.wav) 使用上面的文本和内置音色生成，
为 24 kHz 单声道有符号 16 位 PCM，长 2.64 秒。测试将它复制到临时目录，通过 VoiceXML 发起播放。
Worker 按 16 kHz、20 ms 一帧发送，接收端检查解码后的音频格式、帧数和有声帧比例。
第二通电话使用已移除的临时文件，验证资源缺失时结束通话且没有新音频。

三进程回归会启动 SFU、RoomService 和 Worker。先在同一构建目录显式构建这三个程序和测试目标，
确保测试使用本次编译的服务程序。在上节的 Windows PowerShell 会话中运行以下命令。

```powershell
slate build --preset rtc-xml --compiler llvm-mingw --build-dir $buildDir --tests --targets sfu_node room_service ivr_worker test_ivr_media_supervisor test_ivr_whip_transport
if ($LASTEXITCODE -ne 0) { throw "RTC XML build failed ($LASTEXITCODE)" }
slate test --preset rtc-xml --compiler llvm-mingw --build-dir $buildDir --targets test_ivr_media_supervisor test_ivr_whip_transport
```

WHIP 在发送 SDP 前启动只发音轨的 Opus 编码器，启动失败会结束本次连接。
WHEP 由 PeerConnection 在通知连接成功前启动已协商的接收轨。
两种传输都在各自的锁内处理连接回调和超时。轮询后若已连上，即使此时到达截止时间也继续收发。
若先提交超时，迟到的连接回调无法重新打开该连接。`test_ivr_media_supervisor` 分别覆盖这两种顺序。

### RTC 客服转人工

一个受控房间可配置最多 16 条专用 ACD 路由。沿用现有的 CCXML 会话、
VoiceXML 菜单和 SFU 授权。普通队列路由会向房间添加成员，与受控房间的准入契约冲突。
这里由 RoomService 使用队列的预占和提交操作，保留原始呼叫代际，坐席只拥有当前分配的媒体腿。
客户之间没有共享收听轨。SIP 来电通过网关的独立客户身份参加相同队列，详见[网关设计](../../docs/design/sip-rtc-gateway.md#客服来电)。服务重启后不会恢复排队中的通话。

在 `[ccxml]` 的房间级字段之后为每个目的地添加一项 `[[ccxml.routes]]`。
必填字段为正整数 `exit`、专用队列 `queue`、技能 `skill` 和非负整数 `priority`。
退出码和队列名各自唯一，多条路由可复用同一技能。队列名限 1 至 63 个 ASCII 字母、数字或 `-_.~`，
技能名使用相同限制并排除 `~`。整数须在 C 的 int 范围内。未知字段或无效映射会使整次加载失败。
增量加载省略 `routes` 会保留现有映射，显式传入数组会替换整表。使用 `routes = []` 清空时须先移除依赖项。
C 调用方通过 `ccxml_route_count` 和 `ccxml_routes` 传入配置，`exit_code` 对应 TOML 的 `exit`。
`room_service_app_config_load` 成功返回 0，失败返回 -1 并保留原配置。使用期间保持字符串有效，
销毁服务后再调用 `room_service_app_config_cleanup` 释放 TOML 存储。

需配置 `[auth]` 签名、提示音 Worker 和通话绑定的 SFU。
保持 `[media].call_bound_room_id` 与 `[ccxml].room_id` 一致。`queue_prompt`、客户目录和话单由所有路由共用。

例如菜单返回 7 进入 support，技能 help，优先级 5。返回 9 进入 orders，技能 sales，优先级 10。
RoomService 在菜单退出时确定路由，媒体清理后按该路由入队。每次坐席请求都用当前签名令牌校验技能，
由服务端选择队列。仅有 sales 的坐席看不到 support 的邀约。双技能坐席优先接 orders。
同优先级按 ACD 全局入队序号先到先得，配置顺序无影响。持续的高优先级流量可能使低优先级客户超时。
选单时遍历现有队列项，每项最多对比 16 个授权队列名。预占、拒接和清理均使用原队列。

升级时排空通话并签出坐席，用路由表替换 `agent_queue` 和 `agent_exit`，重新编译 RoomService 及使用配置结构体的调用方，
同时为坐席换发技能令牌。旧字段会导致加载失败。回滚时同样排空，恢复原程序、单队列菜单、配置和令牌。
客户和 SIP 命令保持不变。关闭转人工前移除依赖队列的可选配置，再移除全部路由。
示例和启动步骤见 Voice desk (`remote/call-center/README.md#hand-a-customer-to-an-agent`)。

启用提示音 Worker 后，RoomService 从首次准入开始计时。30 秒内未开始申请提示音时，
服务端结束通话并释放参与者和通话槽。重复加入不延长时限。该规则与是否启用话单无关。

1. 客户正常加入、收听并提交按键。只有成功的 `dialog.exit` 返回匹配整数，且 CCXML
   仍保持本次连接时才排队。对应的退出分支应结束菜单，避免再启动其他对话。
   默认先撤销原收听与提示音发布授权并等待 Worker 关闭，再创建客户队列项。配置排队音时保留原媒体至接听。
2. 已签入且空闲的坐席主动轮询时从有权队列中预占一位客户。每次预占生成新的 `offer_id`。拒接或 10 秒未接听
   会释放坐席并保留原客户的队列顺序。队列等待上限 120 秒。普通队列命令不能操作任一专用队列。
3. 坐席接听且提示音媒体关闭后，分别创建两个 WHIP 发布授权和两个 WHEP 收听授权。每个收听授权只绑定到对方发布源。
   发布和订阅分别使用不同的媒体身份和短期签名令牌。两端先确认发布，再确认收听。
   浏览器示例先发布静音音频，收到对方的首个音频 RTP 包后才确认收听。
   双方报告就绪后才提交配对、置坐席为忙碌并打开麦克风。服务端依赖客户端确认，
   无法据此判断对方实际听到了声音。接收端要单独验证解码和播放。
4. 接听后的媒体连接限时 18 秒。客户从排队起（含振铃和媒体协商）、坐席从接通起，
   15 秒未上报状态就会结束通话。心跳不能延长媒体连接期限。
   挂断先撤销收听和发布授权，再释放队列项。已接通的坐席进入话后处理。
   授权撤销失败时保留身份，由原有清理循环继续处理。部署时需按 SFU 授权表容量、令牌退役时间
   和实际媒体会话数规划并发。进程重启不保留队列。

**可选排队音**。在 `[ccxml]` 设置 `queue_prompt = "waiting.wav"`。文件放在每个候选 Worker 的本地提示音目录。
名称由 1 到 63 个 ASCII 字母、数字、下划线或连字符加小写 `.wav` 组成。可预录音乐和语音提示，
单段最长 15 秒。未配置队列、使用路径或传入空串都会使配置校验失败。默认省略此项。

排队、拒接回队和振铃期间，客户继续使用本通电话的单源 WHEP。这样避免重建收听连接造成的中断，
代价是每通等待中的电话持续占用一个 Worker 会话及原 SFU 发布和收听资源。RoomService 的提示音线程
一次只提交一条 PLAY，按通话、发布者和操作代际匹配结果，成功结束后再播下一轮。每轮限时 20 秒，
轮次之间可能有间隔。文件缺失、播放失败或 Worker 丢失时结束通话，已启用的话单记录为 `failed`。
客户心跳和排队期限独立于播放进度，超时或挂机后撤销媒体并释放队列项。

客户响应中的 `queue_audio: true` 表示保留原收听连接，适用于 draining、queued 和 offered。
接听后 `agent_accept` 先返回 connecting，双方通过状态查询等待凭证。原授权撤销和 Worker 关闭计入
18 秒协商期限。四项新授权全部绑定后才签发令牌，提前确认发布返回 409 `CALL_MEDIA_NOT_READY`。
切换期间失败会结束通话，旧邀约和客户命令随后失效。上线前同步重编配置结构使用方并更新浏览器和
SIP 网关，最后启用该项。回滚时排空通话，移除该项并重启 RoomService，再回退客户端。

**预占归属与故障隔离**。ACD 在队列锁内为客户和坐席同时确定预占归属，队列压缩时一并复制。
普通队列沿用 30 秒租约和显式回收。客服预占由 CCXML 通话负责，自动扫描及显式租约回收均跳过它。
拒接和振铃超时由通话流程回滚配对，双方就绪时提交。媒体协商中挂机须先撤销授权，
未确认撤销时保留该客户和坐席。其他空闲坐席仍能从队首预占下一位客户。

此前为避免普通租约提前回收客服预占，任一未完成的预占达到 28 秒便会阻止全队列发出新邀约。
延长租约仍无法覆盖不确定的故障时长。将决策归属保存在预占上后，无需暂停全队列。
若 SFU 持续不可用，相关配对仍占用容量，新的媒体协商也可能失败。变更仅涉及进程内状态，
升级或回滚前按下文停机顺序排空通话，无需迁移配置或话单。

RoomService 在同一把通话锁内检查截止时间、处理媒体确认和更新心跳。截止时刻即过期。
请求先于后台清理到达时也执行同样的判断。仅振铃超时会让客户回到队列，若客户心跳或排队时间
也已超限，则整通结束。过期的查询不能更新心跳、签发媒体令牌或读取档案。
绑定媒体时会释放锁，返回后须再次检查通话是否仍有效。期间已经挂机的通话保留原结束原因。

浏览器在等待麦克风许可、WHIP 发布、WHEP 收听及首个音频包时，每等待 1 秒查询一次通话状态。
客户使用 `get_call_input`，坐席使用 `agent_status`。查询仍在进行时不叠加请求，媒体就绪也要等
该次查询确认通话代际和邀约仍然匹配，再提交发布或收听确认。协商期间不请求客户资料。
对端挂机后，页面收到失效响应就停止采集并释放连接，迟到的浏览器操作不能重新发布或打开麦克风。

所有操作通过 `POST /api/v1/commands` 发送 JSON，共用 `room_id`、`participant_id`、`type`。
在 `turbomedia-room-control` 受众下，客户持有原来的 `room.call.control`，坐席单独持有
`room.call.agent` 及至少一个匹配的 `room.skill.<技能>`。技能按完整名称区分大小写。
多个 scope 用单个空格分隔，合计最多 255 字节。令牌须绑定当前房间和本人身份。客户操作携带 `call_generation` 和 `interaction_id`，
媒体确认还须附带 `offer_id`。坐席的签入响应含随机 `shift_id`，之后每次操作都要携带它。
针对某通电话的坐席命令还需要 `call_generation` 和独立的随机 `offer_id`。
令牌和签入标识只在页面内存中保存，禁止记录这些值和完整的媒体响应。

**坐席签入与话后处理**。同一个签名身份可在多页使用。仅凭令牌和邀约无法区分不同页面。
因此 RoomService 在通话锁内维护独占的签入记录，ACD 在队列锁内负责可分配状态。
独占单位是一次签入。拿到签名令牌和当前 `shift_id` 的客户端具有同一班次的权限。

```json
{"type":"agent_sign_in","room_id":"room-42","participant_id":"seat-1"}
```

| 命令 | 条件及结果 |
| --- | --- |
| `agent_sign_in` | 不带 `shift_id`。返回 32 位小写十六进制 `shift_id` 和 `agent_state`，通常为 `idle`，未完成话后处理时为 `wrap_up`。重复签入返回 409 `AGENT_SIGNED_IN` |
| `agent_shift_status` | 只查询并续期。返回 `idle`、`paused`、`busy`、`ending` 或 `wrap_up`，不领取邀约 |
| `agent_pause`、`agent_resume` | 空闲时暂离，ACD 置为离线。只有本人可恢复。管理员设置的离线状态禁止自行恢复 |
| `agent_finish_wrap_up` | 仅在本次签入持有话后处理时回到 `idle`。暂离和话后处理期间轮询只返回状态 |
| `agent_sign_out` | 无在途通话时释放签入并返回 `offline`。话后处理仍由 ACD 保留，下次签入后手动完成 |

未签入、错误或失效的班次返回 409 `AGENT_SHIFT_STALE`。已有邀约或通话时修改班次返回
409 `AGENT_BUSY`，不满足转换前提返回 409 `AGENT_STATE_CONFLICT`。通用
`set_call_center_agent_state` 不能改写客服暂离、预占、忙碌和话后处理状态，
C 接口返回 `TURBO_CALL_CENTER_AGENT_MANAGED`，HTTP 返回 409 `AGENT_STATE_MANAGED`。
普通队列继续使用原有租约。仅双方就绪的通话触发话后处理，振铃取消或协商失败直接归还预占。
浏览器遇到撤回的邀约，用原 `shift_id` 查询 `agent_shift_status`，等待通话释放后继续接单。
主动拒接仍会签出。未确认接听时不发送坐席挂机命令。

空闲、暂离或话后处理期间，15 秒没有请求就释放签入。持有邀约或通话时使用原有振铃、
协商和通话心跳期限，清理完成前禁止其他页面接管。班次查询不能代替通话心跳。
每个实例最多同时签入 64 个坐席，名额用尽时返回 503 `AGENT_SHIFT_UNAVAILABLE`。
ACD 在进程内保留每个坐席的状态，签入最多为目录新增 4,096 个不同身份，满额后新身份返回
503 `AGENT_UNAVAILABLE`，已有身份仍可签入。重启清空班次和话后处理。
升级和回滚均须停止新签入、排空通话和话后处理，协调切换 RoomService 和浏览器。
旧坐席客户端必须迁移。客户及 SIP 网关的控制协议、配置和话单格式保持不变。

| 阶段 | 客户命令 | 坐席命令 | 成功响应及约束 |
| --- | --- | --- | --- |
| 排队 | `submit_call_dtmf`、`get_call_input` | `agent_poll` | `agent_state` 为 draining、queued、idle 或 offered，邀约含代际和预占 ID |
| 接听 | `get_call_input` | `agent_accept`、`agent_decline`、`agent_status` | connecting 时等待本人 `publish_id`、`publish_token`、`subscribe_id`、`subscribe_token` |
| 发布 | `call_media_published` | `agent_media_published` | 保存自己的授权后确认 WHIP，双方发布前禁止确认收听 |
| 收听 | `get_call_input`、`call_media_ready` | `agent_status`、`agent_media_ready` | `both_published` 为 true 后建立 WHEP。双方就绪返回 active |
| 结束 | `remove_participant` | `agent_hangup` | ending 表示已开始清理。旧代际或旧预占返回 409，不能用于新通话 |

签名或基本坐席权限错误返回 401。没有匹配技能，或已获邀约后令牌失去该技能，返回 403 `AGENT_SKILL_REQUIRED`。
此时不能续签、接听、确认媒体或查询客户资料。专用队列的通用管理请求返回 403。媒体或队列提交失败返回 503。
示例只将页面和 RoomService 控制路由暴露在同一来源。认证控制接口不会对任意来源开放 CORS。
升级时同步重编 RoomService 和使用其配置结构的代码。回滚前停止新邀约并排空会话，再撤下队列配置和转人工菜单。

SFU 只向已连接的收听端转发。节点锁保护回调执行期间的轨道生命周期，发送前释放会话锁，
让传输线程可以同时报告连接状态。这样允许发布端在收听端协商期间持续发送音频。
上述三进程测试 `test_ivr_whip_transport` 还覆盖坐席鉴权、拒接、超时回队、过期邀约、
协商期间发包、单边未就绪、双向解码和挂机撤销。运行 `test_room_service_app` 验证多个预占不能交叉提交或回滚。

转人工测试要求两端先各自解码至少 5 帧静音，随后才报告媒体就绪。双方进入 `active` 后，
客户侧播放 WAV，坐席侧回送测试音，分别检查对端的有声帧。日志分开记录 WAV 同步加载和启动耗时，
以及启动返回后观察到首个新增发送帧的等待时间。首帧等待预算为 1 秒，包含加载、启动和播放的总预算为 5 秒。
这些时限用于本机回归，不代表线上通话延迟承诺。

### 同队列语音咨询与转接

普通客服房间的咨询操作针对房间成员。这里一个受控房间内可有多通独立电话，
按房间切换可能影响其他客户。RoomService 因此只在已接通的 CCXML 通话上保留一个咨询对象。
进入私聊时客户与原坐席保留已有连接。目标坐席使用独立的 WHIP 和 WHEP，额外占用两个授权槽。
咨询期间客户保持连接，收不到坐席语音，客户的声音也不会发给任一坐席。
此阶段没有等待音。排队音只用于首次接听前。

沿用 `POST /api/v1/commands` 和当前班次、代际与邀约标识。以下为各阶段的增量字段。

| 操作 | 输入与返回 |
| --- | --- |
| 发起 | 原坐席发 `agent_consult`，例如加 `"consult_agent_id":"seat-2"`。目标必须是另一位已签入的空闲坐席，其最近验证的技能须覆盖当前队列。成功返回原通话状态、随机 `consult_id` 和 `consult_state` |
| 接听 | 目标通过 `agent_poll` 收到 `consult:true` 和独立 `offer_id`。沿用接听、确认发布与确认收听命令，每次校验当前令牌。准备阶段目标只接收自己发布的静音探测帧。目标就绪后才切换为私聊 |
| 进度 | 原坐席的 `agent_status` 中 `consult_state` 依次为 `offered`、`connecting`、`private`。前两个阶段客户仍能听到原坐席。目标坐席私聊时返回 `active` 和 `consult:true`，无客户资料 |
| 取消 | 原坐席提交 `agent_cancel_consult` 并附本次 `consult_id`。目标在振铃时用 `agent_decline`，接听后用 `agent_leave_consult`。归还预占。进入私聊前取消保留原媒体，进入私聊后取消须由原坐席确认恢复。迟到的离开咨询命令不能挂断已转接的通话 |
| 转接 | 仅原坐席可在 `private` 时发 `agent_transfer` 并附本次 `consult_id`。成功返回 `wrap_up`。目标保留自己的邀约，须用新媒体确认接手，接通后才可凭 `room.customer.read` 申请弹屏 |
| 结束 | 客户或当前主坐席挂机会结束整通电话，并清理仍在途的咨询。客户的 `interaction_id`、`call_generation` 和媒体阶段的 `offer_id` 全程不变。SIP 网关继续使用原对话 |

**恢复时的媒体隔离。** 仅靠页面刷新无法阻止私聊的在途音频。客户保持原有连接，
私聊中和等待接通时 `get_call_input` 返回 `on_hold:true`，不含坐席或咨询标识。浏览器显示保持并静音，
收到恢复状态后还原客户之前的静音选择。服务端隔离独立于页面轮询和客户是否主动静音。

离开私聊后，接手席的 `agent_status` 返回 `agent_state:"connecting"`、`resume_required:true`
和新的发布、收听授权。原坐席取消私聊时也可直接从响应取得这些字段。关闭旧坐席连接，
点击 **Resume customer call**，用新的 WHIP 发布静音并用新的 WHEP 收到自身探测帧。
沿用当前邀约发 `agent_media_ready`，额外携带本次授权的 `publish_id`。
错用旧发布标识返回 409 `CALL_MEDIA_NOT_READY`。只有 SFU 确认重新配对、命令返回 `active`
后才允许打开麦克风，保留原先的静音选择。额外代价是一次媒体重建和两份授权的退休容量。
RoomService 在通话内拥有这些授权。部分绑定失败也保留已分配的标识用于关闭清理。
等待人工确认和建链共用 18 秒期限，轮询不会延长。超时关闭整通电话，禁止复用私聊发布源。

振铃限 10 秒，媒体建立限 18 秒，私聊要求目标每 15 秒内报告一次状态。目标超时等同取消，
原坐席或客户超时结束整通电话。目标无资格、忙碌或咨询不匹配返回 409 `CONSULT_UNAVAILABLE`，
切换期间返回 409 `CONSULT_PENDING`，浏览器每 250 毫秒查询状态，等待期限为 8 秒，不重复提交切换。
浏览器没有收到切换响应时，用原邀约向服务端查询归属。原邀约失效时停止本地媒体，不再向新通话发送挂机命令。
若 RoomService 无法确定 SFU 是否完成切换，
或恢复及撤销失败时不能保证旧媒体安全，返回 503 并结束该通话，沿用已有撤销与关闭流程。

RoomService 以通话锁保护状态，ACD 在队列锁中同时更新两席。咨询不再入队。访问 SFU 前固定通话，
释放通话锁，返回后再检查终态。SFU 命令 `switch_call_media` 要求专属
`sfu.control.call_media.switch` 权限。签名主体按点分隔，首位为操作编号。
进入私聊（1）和隔离全部收听路径（4）携带客户、原坐席、目标坐席三对发布与收听授权 ID。
重新接通（5）只携带客户和新签发的坐席两对 ID。旧的直连编号 2、3 已删除。
SFU 校验当前配对和切换顺序，在节点锁内一次更换全部接收源、轨道与 RTP 时钟映射。
被保持的收听端不能接收任何发布源。服务端撤销两位坐席的四份旧授权，绑定新的一对授权后才提交转接。
原坐席无法再获取该通话的资料。已显示过的资料由浏览器在交接时清空。
单条话单沿用首次接通时间，`agent_id` 记录最后接手的坐席，不记录咨询过程或分段时长。

升级或回滚时先暂停签入和新来电，排空在途通话后同步切换 SFU、RoomService 和客户、坐席页面。
无需修改 SIP 网关、客户命令或既有话单。真实线路还须验证音频切换边界、丢包和长时间保持。

### 客户匹配与通话记录

默认关闭。单机客服试点可以在已有的 `[ccxml]` 转人工配置中同时设置
`customer_file` 和 `cdr_file`。由 RoomService 在启动时读取`remote/call-center/support-customers.json`，
负责整个受控房间的记录。选择本地追加文件可以沿用现有服务和 Salts 文件接口，免去另行部署数据库。
代价是单写者、固定容量和停机换档。多实例共享历史、挂机后继续编辑工单和重启恢复通话需要另行设计。

**目录。** UTF-8 JSON 文件最多 1 MiB，根对象仅含 `tenant`、`room`、`customers`。
前两项须与 `prompt_worker_tenant` 和 `room_id` 完全一致。最多 1,024 个客户。
每个对象含下列全部字段。ID 用 1 至 63 字节的字母、数字或 `-_.~`，排除单独的点和双点。

| 字段 | 含义与校验 |
| --- | --- |
| `id` | 持久客户 ID，唯一且不得重新分配给其他人 |
| `name`、`tier` | 非空显示名和等级，分别最多 128 和 48 字节 |
| `phone`、`rtc_id` | 至少一项非空，各自非空值唯一。号码保留前导零和可选的前导加号，其余为 1 至 15 位 ASCII 数字。RTC 使用已签名绑定的参与者 ID |
| `tickets` | 最多 8 个工单。每项含 `id`、非空 `title` 和非空 `status`，标题和状态分别最多 160 和 48 字节 |

**协议。** 沿用 `POST /api/v1/join`。客户必须用绑定房间及参与者的 `room.call.control`
才能按 RTC 账号关联。管理端代加的参与者没有 RTC 账号匹配。启用查询的 SIP 网关在同一令牌
追加 `room.call.sip`，并在请求根对象提供 `sip_caller`。空串表示匿名，非空号码只做精确匹配。
缺少权限、未启用目录或网关漏传字段返回 403，非法号码返回 400，重复占用 SIP 槽返回 409。
账号和号码分别得到 `rtc_account` 和 `number_hint`，未匹配或隐藏号码得到 `anonymous`。
保持独立的槽位和 RTC 账号命名，启用时同步升级所有网关。仅有旧控制令牌的加入会按 RTC 处理。

坐席在 `POST /api/v1/commands` 的 `agent_status` 中加 `"include_customer":true`。
只有同时持有 `room.call.agent`、本队列技能和 `room.customer.read` 的接听坐席，在本次
`call_generation`、`offer_id` 匹配且双向媒体进入 `active` 后，响应才含 `customer`。
未授权读取的坐席仍可取得普通通话状态，过期邀约返回 409。客户页面、振铃和媒体授权响应均无档案。
响应使用 `Cache-Control: no-store`。浏览器在挂断或离开页面时清空面板。

`customer` 含 `interaction_id`、`channel`、`match`、`history`。匹配时另有
`id`、`name`、`tier`、`tickets`，无号码和 RTC 别名。历史仅取同一客户最近五条已落盘记录，
按写入倒序排列，匿名历史始终为空。号码只能提示候选客户，坐席须在讨论账户详情前独立核验。
等级仅用于显示，不改变 VoiceXML 路由、队列优先级或业务权限。

**本地 CDR。** 每个通过 CCXML 准入且成功加入的呼叫占用一次记录配额，RTC 重复加入沿用原记录。
提示音准入超时会消耗已预留的配额并写入一条 `timeout`。终态记录覆盖 IVR 结束、排队放弃、
接通和关闭。未到达 RoomService 或在准入前被拒绝的 INVITE 不计入。每条 JSON 后跟 LF，含以下字段。

| 字段 | 含义 |
| --- | --- |
| `tenant`、`room`、`interaction_id` | 目录归属与每通独立生成的 32 位十六进制标识 |
| `channel`、`match`、`customer_id`、`agent_id` | `rtc` 或 `sip`、匹配来源、关联客户和接通的坐席。无关联时 ID 为空串 |
| `started_at`、`duration_ms`、`queue_ms`、`talk_ms` | 加入时的 Unix 秒，单调时钟测量的总时长、入队至双向就绪或结束的时长、双向就绪至结束的时长，后三项为毫秒 |
| `outcome` | `ivr`、`abandoned`、`answered`、`timeout`、`failed` 或 `shutdown` |
| `ticket`（可选） | 与本行 `interaction_id` 一一对应的工单，包含标题、状态及正整数修订号。未创建时省略 |

RoomService 在通话锁内以首次决定结束的时刻计算时长。振铃或媒体协商中主动挂机记为
`abandoned`，坐席 ID 为空，通话时长为零。接通后任一方心跳超时记为 `timeout`，
保留已接听的坐席和通话时长。等待媒体撤销和磁盘同步的时间不计入时长。

**写入与容量。** 由 HTTP 或提示音线程直接执行文件同步会拖延其他呼叫。启用话单时，
RoomService 为文件启动一个写入线程。每次准入预留一条，每次终止只提交一条拥有完整数据的记录。
写入线程按提交顺序追加并同步文件，磁盘操作期间不持有通话锁或话单锁。只有连续同步成功的记录
可进入坐席历史。沿用文件索引保存待写记录，避免额外队列和第二次容量分配。
文件上限 8,192 条，包括已同步、待写和已预留的记录。满额时新呼叫返回 503 `CALL_RECORD_UNAVAILABLE`。
同步期间仍占用原通话槽，最多同时等待 64 通。全部槽位占用时返回 503 `CCXML_CALL_CAPACITY`。

**挂机确认。** 释放参与者后，首次提交话单和等待期间的 `remove_participant` 均返回
503 `CALL_MEDIA_CLOSE_PENDING`。此时客户的 `get_call_input` 和同一参与者重新加入返回
409 `CCXML_CALL_ENDING`。客户端按 `Retry-After` 用原身份确认关闭。同步成功并释放槽位后，
原命令返回 409 `CCXML_CALL_STALE`。写入或同步失败时，停止追加和新准入，当前实例保留失败通话
的身份，相关客户命令返回 503 `CCXML_CALL_FAILED`。客户端须报告失败。管理员须检查磁盘和末行。
同步失败时文件可能已含该行，不得盲目补写。升级前先让客户端支持等待关闭，回滚前排空通话。
启用工单前请确认离线话单读取程序允许下述可选字段。
不覆盖旧记录，不自动截断。异常进程退出可能丢失未完成的记录。跨租户、损坏或末行不完整的文件
拒绝启动。只允许一个 RoomService 实例持有该日志，请使用本地磁盘和受限目录权限。目录、工单和
日志均为明文，禁止置于网页静态目录或提交真实数据。

#### 通话工单

沿用 RoomService 的 `POST /api/v1/commands` 和坐席签名。配置客户目录和话单后，
当前接通坐席除 `room.call.agent` 和本队列技能外还须有 `room.ticket.write`。
`agent_status` 带 `include_ticket:true` 时返回顶层 `ticket`，尚未创建时为 `null`。
无权、尚未接通或仅参与咨询时省略该字段。匿名通话也能建单，不能按匿名身份检索历史。
`room.customer.read` 独立控制客户弹屏，匹配客户的历史记录可含已归档的工单。
只读目录的 `tickets` 保持原样。

```json
{
  "type": "agent_set_ticket",
  "room_id": "room-42",
  "participant_id": "seat-1",
  "shift_id": "<本次签入返回值>",
  "call_generation": 7,
  "offer_id": "<当前邀约返回值>",
  "ticket": {"title": "核对配送进度", "status": "open", "revision": 0}
}
```

使用当前签入、通话代际和邀约。工单仅接受三个字段。标题为 1 至 72 字节 UTF-8，
拒绝 ASCII 控制字符和全空格标题，勿写入号码、凭据等敏感信息。状态为 `open` 或 `resolved`。
新建使用修订号 0，更新提交上次读取的修订号。成功返回当前通话状态和修订号加一的工单。
格式非法或修订号不能再递增返回 400 `INVALID_TICKET`，未启用记录或无写权限返回
403 `TICKET_FORBIDDEN`，尚未接通返回 409 `TICKET_NOT_ACTIVE`，修订冲突返回
409 `TICKET_STALE`。遇到冲突先重新读取，人工核对后再提交。原有签入、技能和邀约检查继续生效。

浏览器点击保存即提交一次写入，在结果返回前禁用重复提交和咨询操作。
坐席主动挂机时立即停止麦克风，等待在途保存结果后再提交挂机。保存未确认时提示坐席，
不会自动重复写入。客户抢先挂机、页面被强制关闭或网络中断仍可能使保存无法确认。

通话锁串行处理工单和转接。工单留在原通话，接管后新坐席须独立具备权限，原邀约失效。
保存成功只更新内存，挂机和话单一同同步到磁盘，进程异常退出可能丢失在途工单。
采用同一条话单可避免转接重复建单及两个文件的提交顺序问题，代价是挂机后不能再改状态。
新程序可读取无工单的旧话单。先升级服务与页面，再签发权限。回滚前停止签发、排空、
停机归档带工单的日志并给旧程序配置新的空文件。历史不会自动迁移或删除。

#### 运营统计口径与录音边界

主管使用绑定房间及本人参与者 ID、受众为 `turbomedia-room-control` 的
`room.ops.read` 签名令牌调用同一命令入口，无需坐席签入。

```json
{"type":"get_call_operations","room_id":"room-42","participant_id":"supervisor"}
```

成功返回 `ok:true`、`calls`、`rtc`、`sip`、`connected`、六个与话单终态同名的计数、
`queue_ms`、`talk_ms`、`tickets_open` 和 `tickets_resolved`。工单按挂机时的最终状态计一次。
无对应签名返回 403 `OPERATIONS_FORBIDDEN`，未配置记录或无法给出可靠汇总时返回
503 `OPERATIONS_UNAVAILABLE`。归档后统计从新文件开始。

主管页面 (`remote/call-center/README.md#supervisor-workspace`)独立使用此命令，进入页面和手动刷新时各取一次。
不加入房间、不签入班次、不申请媒体。选择角色只改变界面，访问权限仍由 RoomService 校验。
页面按 `connected / calls × 100%` 计算接通率，分母为零时显示破折号。时长显示为累计时分秒。
刷新开始即清空上次结果，失败不沿用旧数。签出及离开页面清除令牌和视图，旧请求不能回填新会话。
未提供实时队列、在线坐席、时间筛选或跨归档汇总。

统计范围为本实例当前打开的单房间话单。以 `interaction_id` 为单位，跨坐席咨询、取消、
重新邀约和转接都不增加通话数。RTC 和 SIP 的[转接回归](../app/room_service/tests/test_ivr_whip_transport.c#L1952)
核对原坐席、新坐席和话单中的标识，并验证话单归属最终接手的坐席。
总通话数按渠道和终态分别统计。曾接通量依据非空 `agent_id`，即使接通后超时或停机也计入。
`answered` 仅表示正常接通并结束。累计 `queue_ms` 包含未接通客户的等待时间。
`talk_ms` 从首次接通算到通话终止，包含咨询时间，不能直接用作单个坐席的发言时长。

RoomService 内部汇总在话单锁内读取已同步行数，随后在锁外排序独立的行指针副本，
保留历史顺序。每次最多处理 8,192 行，正在同步和预留中的行均不参与。重复标识、
写入失败或累计时长超过可精确表示的 JSON 整数范围时拒绝生成汇总。
汇总不返回号码、客户标识、工单正文或坐席名单。

整房录音会选择房间里的多条发布轨。客服房间可有并行电话及私聊，不能用整房录音代替单通录音。
单通录音的验收需覆盖明确同意、最小权限、保留与清理、私聊停录、转接分段以及客户撤回同意。
本轮禁用客服房间录音。RoomService 的 CCXML 房间和 SFU 的 `call_bound_room_id`
对通过控制鉴权的 `start_recording` 返回 403 `CALL_RECORDING_FORBIDDEN`，直接启动录音也失败。
普通房间保持原行为。部署时须同时升级两端，保持房间配置一致。

#### 停机和重启

正常停机先关闭 HTTP 监听。RoomService 在通话锁内为尚未结束的通话记录同一停机时刻和
`shutdown`。已开始挂机的通话沿用原来的结束原因。随后按正常挂机顺序撤销 SFU 授权、
关闭 Worker 媒体、释放队列与坐席、移除参与者并结束 CCXML 会话。启用本地话单时，
提示音线程在确认写入结果后释放槽位。销毁话单存储前等待写入线程退出，再关闭文件。
未配置提示音 Worker 时，停机线程直接清理通话，此配置不支持话单。

启用 Worker 时，停机线程等待提示音线程清理通话。等待预算为 5 秒，关闭 HTTP 监听和线程退出另计。
超时检查时仍有通话待清理，`room_service_app_server_stop` 返回非零，保留服务对象、控制通道和 SFU 客户端。
宿主应保持依赖可用，在阻塞解除后对同一对象再次调用 `stop` 或 `destroy`。

停机清理期间若断开事件处理失败，或本实例发生话单同步失败，即使通话槽已释放，`stop` 也会返回非零。
关闭失败的日志时 `destroy` 会报告存储错误。再次调用只完成剩余清理，不能补写失败的话单。
断开事件处理失败且话单写入成功时，结果为 `failed`。

独立命令行服务收到正常停机信号时调用 `destroy`，失败则以非零退出码结束。
计划停机应先停止新来电、排空队列，再停 RoomService，最后停 Worker 和 SFU。

重启会读取已落盘的历史，队列、活跃媒体和未完成话单不会从文件中恢复。通话代际只在同一
RoomService 实例内递增。新实例可能复用同一数字。为避免引入持久化计数器及其停机同步要求，
RoomService 为每次新通话生成 128 位随机 `interaction_id`。启用话单时沿用该标识，
关闭话单时只在内存保存。生成失败拒绝准入。强制结束进程或断电可能丢失未完成的记录。

升级或回滚先停止新呼叫、排空现有会话，再同步切换 RoomService、浏览器页面和 SIP Gateway。
重新加载旧页面后再开放来电。旧客户端缺少必填字段，新客户端拒绝缺少标识的加入响应。
无需迁移话单或普通房间。回滚到仅检查数字代际的实现后，须确保旧控制请求已停止。
浏览器收到代理的 HTTP 502 或 504 时提示服务不可用，无法确认挂机时会另行说明。

使用 `test_room_service_app` 验证原实例停机后重新加入取得新代际。SFU 暂时不可用时，
停机保留通话，恢复后只写一条 `shutdown` 话单。另一个用例在断开时执行无效的接听动作，
验证停机返回失败且只写一条 `failed` 话单。两个用例都重新打开文件验证落盘结果。

[独立进程重启测试](../app/room_service/tests/test_ivr_whip_transport.c#L2322)在准入后、分配媒体前
终止 RoomService 子进程，保留 SFU、配置文件和签名令牌。新进程重新创建房间并分配原 SFU。
RTC 在重新加入后、SIP 在新来电收到坐席邀约后，分别以相同数字代际重放旧挂机请求。
两条路径都须收到 409 `CCXML_CALL_STALE`，随后继续验证菜单或坐席通话。此测试不覆盖
进程崩溃后恢复在途媒体或补写未完成话单。

#### 上线和回滚

重编使用 `room_service_app_config_t` 和 `gateway_config` 的调用方。
排空后同时切换目录、[网关配置](../app/sip_gateway/README.md#optional-caller-matching)和令牌。
更新档案需重启。容量接近上限时，排空、停止、归档并配置新文件，弹屏历史只查询当前文件。
关闭时排空并移除两个路径、网关查询开关和附加权限，保留原始记录。通过 Slate 运行
`test_room_service_app`、`turbo_media_test_sip_gateway` 和 `test_ivr_whip_transport`。
前者覆盖截止时刻的判断，最后一项复用同一 SIP 槽依次验证接通后、振铃时和媒体协商中收到 BYE，
逐条核对话单并检查旧邀约失效、坐席释放和 SFU 会话清理。

### 客服 TODO

逐项用正式测试验收。P0 是扩大试点前的可靠性要求。P1 和 P2 是候选能力，涉及协议、
数据格式或部署变化的事项在设计确认后实施。

#### P0 · 通话隔离与回收

- [x] Web 端撤回邀约后保留班次，挂机前等待已提交工单，保持时显示提示并静音。
  浏览器回归 `remote/call-center/test/browser_ivr.test.js` 覆盖撤回与接听竞态、保存成功和失败、
  静音偏好及恢复确认。[恢复媒体回归](../app/room_service/tests/test_ivr_whip_transport.c#L1919)
  验证旧授权失效、静音探测、拒绝过期发布标识和重新接通。
- [x] **HIGH · 准入超时**。启用提示音 Worker 后，分别在开启和关闭话单时模拟加入后客户端失联。
  30 秒未申请提示音应释放参与者和通话槽。同一身份再加入须获得新代际，旧请求返回 409。
  [两种配置的回归](../app/room_service/tests/test_room_service_app.c#L5915)验证只有开启话单时才写入一条 `timeout`。
- [x] **HIGH · ACD 故障隔离**。以两名客户和两名坐席验证。第一对撤销授权受阻超过 30 秒时，
  第二对仍可接听。第一对不可重新分配，恢复后只释放一次。明确预占过期与回滚的唯一决策者。
  [预占回归](../app/room_service/tests/test_room_service_app.c#L5816)在 SFU 恢复后、
  第一对重试撤销前完成第二对的媒体绑定和双端就绪确认。
- [x] **HIGH · 重启隔离**。[RoomService 两项回归](../app/room_service/tests/test_room_service_app.c#L5749)
  在同一测试进程内销毁并重建 RoomService，复用账号、令牌、SFU 和数字代际。
  RTC 关闭话单、SIP 开启话单时，旧标识的七类客户命令均返回 409，新通话可正常挂机。
  [迁移和回滚](#停机和重启)须同步更新两端。独立进程测试另行验证旧挂机请求。
- [x] **MED · 话单写入隔离**。[话单回归](../app/room_service/tests/test_room_service_app.c#L5610)
  暂停文件同步，验证另一通电话仍可推进 VoiceXML 菜单、超时回收和挂机。菜单测试模拟 Worker
  的会话响应和就绪通知。同步失败时拒绝新准入，重复挂机不重复追加，停机超时保留待写记录。
  [容量与历史](../app/room_service/tests/test_room_service_app.c#L6712)覆盖待写占额和同步前后可见性。
- [x] **联合回归**。Windows x64 和 Linux x64 使用 `rtc-xml` 各通过 7 组、128 项。
  本轮使用本机回环、测试证书和合成来电。以下结果来自独立用例。

| 场景 | 观察结果 |
| --- | --- |
| [SFU 停止后恢复](../app/room_service/tests/test_room_service_app.c#L5816) | 两对呼叫完成清理后，客服队列的客户和坐席条目各 0，未接通坐席回到 available，接通坐席完成话后处理才回到 available。重复回滚旧预占失败 |
| [SIP 来电](../app/room_service/tests/test_ivr_whip_transport.c#L2363) | 接通、振铃时挂机、协商时挂机各一通。最终坐席轮询为 idle，话单为 1 条 answered 和 2 条 abandoned。迟到的媒体确认返回 409 |
| [媒体释放](../app/room_service/tests/test_ivr_whip_transport.c#L1675) | 每通 SIP 挂机后查询 SFU，媒体会话、参与者和已发布轨道均为 0 |
| [排队和协商](../app/room_service/tests/test_room_service_app.c#L6935) | 用指定时间验证 120 秒排队、18 秒协商和 15 秒心跳截止边界。传输用例另实测 10 秒振铃超时，旧邀约失效后重新分配 |
| [重复与迟到事件](../app/room_service/tests/test_ivr_control_adapter.c#L895) | 同一消息重传只回放结果。旧操作代际和冲突的重复终态无法覆盖已提交结果。媒体监督测试验证超时后迟到的连接回调无效 |

#### P1 · 客服运营

- [x] Web 工作台 (`remote/call-center/README.md#supervisor-workspace`)按客户、坐席和主管分区。
  客户可用实体键盘选单，坐席可选择本地来电铃声，主管只读已落盘汇总。
  页面回归 `remote/call-center/test/browser_ivr.test.js` 覆盖无权限、迟到响应、空结果、
  无效统计、切换角色、来电提示与按键重复。
- [x] 排队音与等待提示。可选 `queue_prompt` 复用原收听连接。
  [媒体回归](../app/room_service/tests/test_ivr_whip_transport.c#L2711)覆盖无坐席时循环播放、
  振铃超时回队、客户心跳超时、文件缺失、RTC 和 SIP 接通前静音及挂机清理。
- [x] 坐席签入、暂离和话后处理。[RTC 与 SIP 回归](../app/room_service/tests/test_ivr_whip_transport.c#L2057)
  验证重复签入、旧页面接听和挂机、暂离、签出重入及话后处理。
  [队列测试](../app/room_service/tests/test_room_service_app.c#L7102)覆盖管理写入冲突、失效边界和身份容量。
- [x] 多队列和技能路由。[路由表测试](../app/room_service/tests/test_room_service_app.c#L7017)
  验证配置原子替换、拒绝旧键及通用接口隔离。[队列测试](../app/room_service/tests/test_room_service_app.c#L7141)
  覆盖跨队列优先级、同级全局入队顺序、坐席互斥及拒接回队。
  [RTC](../app/room_service/tests/test_ivr_whip_transport.c#L2057) 和
  [SIP](../app/room_service/tests/test_ivr_whip_transport.c#L2363) 分别进入 support 和 orders，
  覆盖技能筛选、邀约后换令牌及客户资料隔离。
- [x] [同队列语音咨询与转接](#同队列语音咨询与转接)。
  [坐席状态](../app/room_service/tests/test_room_service_app.c#L7186)覆盖独占预留、超时边界、撤销和双方提交。
  [三方媒体](../app/room_service/tests/test_ivr_whip_transport.c#L1952)覆盖拒接、私聊、取消恢复、迟到命令、
  接管后原坐席失权和媒体数量回落。[SIP 回环](../app/room_service/tests/test_ivr_whip_transport.c#L2363)
  验证转接前后双向音频、BYE 和最终坐席话单。
- [x] 客服房间禁录、通话工单与运营统计。[RoomService](../app/room_service/tests/test_room_service_app.c#L7017)
  和 [SFU](../app/sfu_node/tests/test_sfu_node_app.c#L3456) 均拒绝整房录音。
  [工单转接](../app/room_service/tests/test_ivr_whip_transport.c#L1952)覆盖写权限、修订冲突、私聊隔离和转接失权。
  [SIP 统计](../app/room_service/tests/test_ivr_whip_transport.c#L2363)验证三通来电只计一张已解决工单。
  [话单回归](../app/room_service/tests/test_room_service_app.c#L6712)覆盖同步前后、重启、重复标识与累计时长上限。
  单通录音保持关闭，后续须另行确定同意方式、授权主体和保留期。

#### P2 · 智能客服

- [x] [VoxRT ASR 与 VoiceXML 离线评估](#语音菜单离线评估)。验证噪声、无输入、打断、取消和迟到结果。
  [浏览器英文语音试点](#浏览器英文语音菜单试点)按整句精确匹配建议按键，须由客户确认。
- [ ] 实时字幕、摘要和坐席辅助。明确数据使用范围，验证敏感信息处理和访问隔离。
- [ ] 机器人转人工。验证同一客户交互可延续，人工接通后机器人停止收发媒体。

### 语音菜单离线评估

**2026-12-21 结论。** 保留 DTMF。英文 RNN-T 值得继续做受控试验，但强噪声下整句命中率低，
中间结果还可能提前命中选项。[RoomService](../app/room_service/src/room_service_voice_dialog.c#L206)
支持带英文标签的按键菜单，[播放入口](../app/room_service/src/room_service_voice_dialog.c#L278)
仍拒绝可打断的提示。客服房间继续禁录。

#### 样本与计分

在无网络、只读、非特权的 Linux x86-64 容器中使用
[VoxRT ASR Linux 0.1.2](https://github.com/VoxRT/voxrt-asr-linux/releases/tag/v0.1.2)
的 C 接口和 [streaming_medium_pc.vxrt 0.1.2](https://github.com/VoxRT/voxrt-asr-models/releases/tag/v0.1.2)。
两件资产的 SHA-256 均与发布清单一致。运行库受[专有二进制许可](https://github.com/VoxRT/voxrt-asr-linux/blob/v0.1.2/LICENSE-BINARY)
约束。英文模型源自 NVIDIA NeMo，详见[模型来源与署名](https://github.com/VoxRT/voxrt-asr-models#provenance--license)。
本次没有分发 SDK 或模型，也未验证 Windows ASR、中文及真人通话。

1. 按上文 LinnetTTS 0.3.0 离线步骤使用 FP16 权重和 f1、m1 两个音色。基础菜单为
   `Technical support`、`Order status`、`Billing`、`Sales`，改词菜单把后两项换成
   `Billing questions` 和 `Sales department`。每句结尾加句点。两套菜单共用前两项样本。
2. 原音为 24 kHz 单声道。用 SciPy `resample_poly` 重采样至 16 kHz。
   PCMU 路径从原音转 8 kHz，做一次 G.711 μ-law 编解码再转 16 kHz。噪声路径分别向
   16 kHz 清晰音频加高斯白噪声，标准差为全段 RMS 乘 `10^(-SNR/20)`，NumPy
   `default_rng(20261221)`。各路径四舍五入、限幅为有符号 16 位 PCM。
3. 每个解码器独占一个会话，逐句 reset。PCM 除以 32768 转 float，每次送 320 个样本，
   最后一帧按实长送入。顺序拼接各次 push 和 stop 返回的增量，中间不补空格。
   英文转小写、去首尾空白和句末的逗号、句点、问号、感叹号，再与整条菜单词比较。
   每格分母为四个目标乘两个音色。下表是离线整句匹配，未测网络延迟、端点检测或线上转接率。

| 输入 | RNN-T 基础 | RNN-T 改词 | CTC 基础 | CTC 改词 |
| --- | ---: | ---: | ---: | ---: |
| 清晰 | 6/8 | 8/8 | 6/8 | 5/8 |
| PCMU 往返 | 6/8 | 8/8 | 6/8 | 5/8 |
| 10 dB | 4/8 | 4/8 | 4/8 | 4/8 |
| 0 dB | 2/8 | 3/8 | 1/8 | 1/8 |

两个解码器在清晰和 PCMU 路径都把 `Sales` 识别为 `sails`。改词后 RNN-T 在清晰和电话转码
样本表现更好，CTC 表现下降。样本量很小，改词是在看到首轮结果后提出的，不能外推到真实客户。

#### 失败边界与后续接入条件

- **HIGH · 提前选单。** 将 `Technical support.`、400 ms 静音和 `Do not transfer me to sales.`
  拼接后连续送入。两音色分别走清晰与 PCMU 路径，RNN-T 四次均在送入 1060 ms 音频时暂时命中，
  CTC 一次在 2180 ms 命中。最终八次均不匹配。这是已送音频长度。禁止依据中间文本、包含关系
  或同音替换转接。语音开始信号只可用于请求打断，选单须等待端点确认及 stop 尾段。
- **HIGH · 空文本和取消。** 4 秒静音和 4 秒纯白噪声在两个解码器均返回空文本。
  部分带噪语音也返回空文本，不能仅凭空文本判定 `noinput`。取消测试分别以 m1 否定句、
  f1 技术支持请求送入前 61 帧，直接 reset 后输入静音，两种解码器合计四次均未输出前句残留。
  此处未测试并发调用。后续应由单一 Worker 线程持有会话，取消后停止投递，迟到结果由通话及采集代际拒绝。
- **MED · 菜单外输入。** 否定句和 `I need to change my address.` 覆盖两音色四路径，
  `Technical support is not what I need.` 和包含两个菜单词的完整提示覆盖两音色、清晰及 PCMU。
  每个解码器 24 条最终文本均未误选。提示音回放样本未模拟真实扬声器回声或双讲。
- **解释器边界。** TurboSCXML 的 `tests/voicexml/test_voicexml_cmeta_session.c`
  中 `isolates late speech and barge-in signals across exact menu retries` 验证播放结束后
  无输入、打断后无匹配、取消重试、拒绝旧打断及旧选择，最后只接受当前代际的选择。
  这是 Provider 契约测试。它不向 RoomService 发送 ASR 结果。

### 浏览器英文语音菜单试点

**范围与选择。** 默认关闭。RTC 客户在提示结束后点击 Speak，浏览器仅采集这次主动输入。
菜单阶段没有客户 WHIP 发布。选择在现有同源代理内识别，免去新建 SFU 发布授权和把客户音轨
送入 Worker，也避免浏览器识别服务将音频发送到未知的云端。代价是一次音频上传、一个有状态的
Linux 解码线程和人工确认步骤。保留所有按键操作，SIP、坐席、排队和私聊均不接入识别。
部署步骤与校验值 (`remote/call-center/README.md#optional-english-voice-menu`)列出节点要求和许可。

**菜单权限。** 当前通话的客户令牌须同时有 `room.call.control`、`room.call.speech`，
绑定原房间和参与者。按原契约调用 `get_call_input` 时带 `include_speech:true`。
RoomService 检查通话代际、交互标识、当前菜单及签名。播放中、无额外权限、SIP 身份、
无标签或已转人工时均省略 `speech_choices`。示例返回如下。

```json
{"ok":true,"input_generation":5,"speech_choices":{"1":"technical support","2":"end call"}}
```

每项必须有单个有效 DTMF 键。`<choice dtmf="1" next="#support">Technical support</choice>`
使用 VoiceXML 精确短语。采集准备期间复制解释器提供的短语，转为小写，最多 48 字节，
只允许英文字母及词间单空格。歧义短语、带标签的重复键、缺少按键或不支持的语法拒绝采集。
未标注的键保留原行为。代理启用时在成功的命令响应中返回 `X-IVR-Speech: 1`。

**识别请求。** 同源浏览器向本地代理 `POST /api/v1/menu-speech`，沿用客户 Bearer 令牌。
`X-IVR-Menu` 是仅含 `room_id`、`participant_id`、`call_generation`、`interaction_id`、
`input_generation` 的 JSON 对象。请求体为 `application/octet-stream`，16 kHz 单声道
有符号 PCM16 小端，必须携带长度，2 至 128000 字节且为偶数。AudioWorklet 最多采集
64000 个样本。客户点击结束或到达上限后，页面先停止麦克风，再发送音频。取消、按键、页面隐藏、
换菜单、进入排队或挂机使待处理结果失效。迟到的麦克风授权也会释放。

代理在推理前后向 RoomService 复核菜单，只使用服务端提供的候选。一个解码线程独占一个
RNN-T 会话，空闲时才转交音频，不排队。加入 stop 尾段后按上文规则整句匹配，随后 reset。
已进入同步推理的工作会运行至结束，取消后丢弃结果。代理不记录音频或逐字稿。
成功仅返回 `{"digit":"1","input_generation":5}`，无匹配时 `digit` 为 `null`。
400 表示格式错误，403 表示未启用或无权使用当前菜单，409 表示结果过期，503 表示解码器忙，
502 表示代理无法完成校验。点击确认才以原代际提交 `submit_call_dtmf`，服务端继续拒绝过期输入。
不自动重试、不按部分文本选单，不改变 VoiceXML 的超时和打断行为。

**升级与回滚。** 先更新 RoomService，再部署代理和浏览器并签发试点权限。撤销权限并排空试点通话，
取消代理模型配置即可停用。旧 RoomService 回滚前须把示例的带文字选项换回无文字的按键选项。
无需修改话单。尚需真人样本评估端点、回声、噪声、误转率、并发和等待时间。

#### 语音菜单与人工坐席联合验收

在隔离测试房间使用 `remote/call-center/support.ccxml` 和
`remote/call-center/support.vxml`。在临时副本中将提示正文换成
`<audio src="menu.wav"/>`，把 [测试 WAV](../app/room_service/tests/fixtures/linnet-menu.wav)
作为 Worker 的 `menu.wav`。设 `queue_prompt='menu.wav'`，将退出码 7 路由到
`support` 队列、`help` 技能。启用空客户目录和独立的空话单文件。按上文启用 Linux 代理，
用两个浏览器页面分别签入客户和具有 `room.call.agent`、`room.skill.help`、
`room.ticket.write` 的坐席。仅在测试环境使用合成麦克风。观察请求次数和轨道状态，
避免记录请求体和令牌。

| 步骤 | 验收条件 |
| --- | --- |
| 客户开始说话后取消，再说 “Technical support” | 取消释放音轨且无上传。第二次只上传一次，显示 Confirm key 1，尚无 DTMF。 |
| 确认后等坐席振铃 | 仅提交一次本轮 1 号键。两条菜单采集轨道均结束，坐席尚未开启麦克风。 |
| 坐席接听，客户发送 440 Hz，坐席发送 660 Hz | 双方使用新音轨。分别测量接收端音频的频谱峰值，客户应收到 660 Hz，坐席应收到 440 Hz。 |
| 坐席保存工单，客户挂机 | 双端麦克风关闭。仅一条 `answered` 话单，含接听坐席和第一版工单，无识别文本。 |

另用空话单文件、同一服务进程和同一客户标识连续拨四通。第一通撤去语音权限，确认没有语音入口后按 2。
第二通输入静音，确认无候选后按 2。第三通在识别请求发出后立即按 2，确认没有追加选择。
第四通在采集中挂机，确认无上传、无按键。每次等待关闭完成再拨下一通。检查四个不同的
`interaction_id`，再由持有 `room.ops.read` 的主管调用 `get_call_operations`，
预期 `calls=rtc=ivr=4`，接通数、通话时长和工单数均为零。

### 剩余联合用例

1. **RTC IVR**。浏览器已用合成输入跑通上述回环。还需在真实麦克风和原生 RTC 设备上验证
   接听、预录提示、DTMF 分支、取消及挂机，补测 Worker 故障和容量不足时的端到端行为。
2. **SIP 和会议**。验证外部生产中继来电、坐席拨出、CANCEL 与接听竞态、BYE、
   IVR 转接、两人桥接，以及混合会议中的 PIN 隔离、媒体可见性及单个成员退出。
3. **音视频服务**。注册具体的订阅、静音和录制动作。用一条视频协助会话验证脚本选择正确的
   音视频轨，录制完成事件回到对应 SCXML 服务，并在取消后释放所有资源。

各阶段用现有 TurboSCXML 与 TurboMedia 测试入口验证适配契约，再运行真实终端、SFU、脚本宿主
及 Worker 的联合用例。组件测试覆盖重复和乱序终态、旧代际、队列满、脚本更新和停止。联合用例
覆盖信令断开后媒体资源归零，以及关闭一条腿时其他通话继续工作。迁移按服务路由启用，回滚时
先停止受控入口的新呼叫并排空或终止现有会话，然后恢复原部署。脚本引擎不可用时，受控入口
返回明确失败。
