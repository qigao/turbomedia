# GB/T 28181 双向实时预览：实现边界

首版以 GB/T 28181-2016 的实时预览为目标，TurboMedia 同时承担下级设备的
平台和上级平台的设备或网关。协议层位于 `sip/gb28181`，目前供仓库内宿主使用。
与 2022 版及具体厂商的互通性需要另行验证。

## 已实现的信令

- 平台通过 `sip_agent_create_with_registrar_user` 接收地址为平台 ID 的
  REGISTER，设备通过 `sip_registration_create_named` 保留上级 ID。请求行和
  Digest 都使用同一 URI，普通 SIP agent 仍按 RFC 3261 处理主机名注册目标。
- `gb28181_registrar` 使用预配置账号执行 Digest 认证。默认账号 profile
  使用 SHA-256 和 `qop=auth`，旧设备可逐账号显式启用 MD5。nonce 绑定
  对端路由且有期限，校验 nonce 计数和同 Call-ID 的 CSeq。旧式无 qop 的
  MD5 nonce 只能成功使用一次。宿主负责监听域和对端路由的准入。
  注册表最多保存 32 台设备，按注册期限和保活期限分别判断在线状态。
  重新绑定会使旧路由的保活、目录和目录结果失效。
- `gb28181_device` 复用 SIP 注册、续期和注销。宿主从同一 SIP owner
  调用 poll，确认注册后定时发送保活。收到上级目录查询后，设备逐页发送
  配置的通道列表，每页收到 SIP 2xx 后才推进下一页。设备每次最多运行
  一个 MANSCDP 发送事务并保留一个目录查询。
- 双方通过 SIP MESSAGE 交换 MANSCDP Keepalive、Catalog 查询及目录响应。
  平台按设备 ID、路由和 SN 关联同一查询的分页响应，收齐后发布，每台设备
  最多 64 个通道。每个 XML 正文最多 3072 字节，每页最多 16 项。输入可读
  UTF-8 和本地 libxml2 验证过的 GB2312，输出为 UTF-8。解析禁用外部资源加载，
  并拒绝 DTD。库复用 FFmpeg 的现有 vcpkg 依赖中已安装的 libxml2，通过独立
  Slate target 链接。libxml2 须提供 `XML_PARSE_NO_XXE`（2.13 或更新）。
- 平台通过 INVITE 和 `Subject` 请求指定通道，设备读取通道 ID 后由宿主决定
  是否接受。首个 SDP profile 协商单路 IPv4 UDP `PS/90000`，包括 `s=Play`、
  `y=`、媒体地址、动态 RTP 载荷类型和收发方向。会话的 ACK、BYE 和 SIP
  事务仍由已有 SIP agent 处理。

宿主提供 SIP 传输和对端路由、设备账号、通道列表及会话管理。SIP 测试
使用两端 SIP agent。实时视频测试在协商后使用本机 UDP，真实摄像头和上级
平台仍需互通验证。

## 已实现的媒体链路

- `preview_media.h` 将单路 Annex B H.264 封装为 MPEG-2 PS 和 RTP，或
  从 RTP 还原 H.264。关键帧带系统头和节目流映射，长帧分成多个 PES。
  独立 FFmpeg 解复用器可以读取生成的 PS。接收支持 RTP marker 和下一个
  连续 PS 包起点两种包边界，并在掉包后等待带 SPS/PPS 的 IDR。
- `preview_udp.h` 在生成 SDP 前通过 CNet 绑定 IPv4 RTP/RTCP 端口对。
  RTP 使用偶数端口，RTCP 使用下一端口。宿主用已确认的 SDP 启动收发，
  进度循环使用 `poll`，BYE 或停止后用 `close` 排空两个套接字。
  RTCP 使用现有 RTP 会话生成 SR/RR，只处理已准入端点的首个 SR/RR。
- Windows/Linux 的 `preview_runtime.h` 可订阅现有 Annex B H.264 / 90000
  轨道作为设备侧视频源，也可将平台侧收到的帧发布为 ServerRuntime 视频源。
  设备侧订阅要求源轨道交付完整 Annex B access unit。

### 平台侧接入 StreamGraph

1. 宿主用 `gb28181_preview_runtime_open_rtp_publisher()` 创建 Runtime 源，并指定输出 SSRC 和初始 RTP 序号。
2. 在接收 leg 的配置中将 `receive` 设为 `gb28181_preview_runtime_publish_rtp`，`context` 传入该 publisher。
3. 将 StreamGraph 的 `media.runtime_source` 指向同一个 `vhost/app/stream`，再连接 `rtp.depacketize`。绑定同一 ServerRuntime 并准备图之后开始接收。
4. 停止并关闭 UDP leg 后调用 `gb28181_preview_runtime_close_rtp_publisher()`，让订阅该代源的图收到结束事件。

接收端复用 H.264 RTP 封包器，将一个 Annex B access unit 变为完整 RTP 包。RTP 时间戳使用 90 kHz PTS 的低 32 位。UDP owner 持有并反复使用一块数据包缓冲区，ServerRuntime 在同步发布返回前结束借用，跨线程消费由 StreamGraph 的有界输入队列复制。发布失败结束接收 leg，已经接纳的包可能构成该 access unit 的前缀。将封包放在 GB 接收出口可以直接使用现有 Runtime/RTP 图和订阅机制，代价是运行时边界需要重新封包，RTP 输出也无法表达独立 DTS。

## 模块边界

- SIP 层负责消息、事务、对话、传输和计时；GB 层通过 SIP 公开接口处理
  注册、MESSAGE 与实时预览会话。现有高层 SIP 客户端的呼叫流程要求音频，
  不应假设其可直接处理 GB 的纯视频会话。
- GB 层拥有设备注册状态、目录、保活和预览会话状态；媒体源及接收输出由
  宿主通过明确的适配边界提供。注册表是设备在线状态的事实源，不能只凭
  一次 UDP 发送成功判断对端在线。
- GB 消息体和会话参数的解析、校验与生成属于协议层；MPEG-PS、RTP、
  实际网络 I/O 和媒体转发分别留在已有模块。不得将通用 SIP/SDP 实现的
  已有行为直接标为 GB 互通性。

## 首版行为

1. 平台侧接受设备注册和续期，执行配置的认证策略，处理注销与超时；
   接收保活，发起目录查询并关联响应。
2. 设备侧向上级注册、处理认证挑战和续期，发送保活，响应目录查询。
3. 平台侧向指定通道发起实时点播；设备侧校验点播请求并建立对应会话。
   双方处理成功、拒绝、超时、取消及 BYE，媒体端点在会话结束后释放。
4. 视频媒体使用双方协商的 PS over RTP；接收与发送分别对接现有媒体流。
   支持的传输方式、编码及设备差异应以实现和互通测试为准。

首版不包含录像回放、云台、报警、对讲和完整平台级联。设备目录和会话的
容量、超时及错误语义必须在接口实现时明确；超限应返回错误，不静默截断。

## 实施与验证

实时媒体由每条已协商会话的宿主线程驱动。发送方借用一个 Annex B H.264
access unit，按附录 C.1 封装为一个 PS 包，再分片到匹配 SDP 的 RTP
payload type 和 SSRC。按 RTP 序号顺序同步提交数据报。单次发送只持有一个
数据报缓冲区，传输回调必须在返回前消费或复制数据。若中途拒绝，当前帧
作废，序号保留缺口，恢复从含 SPS/PPS 的 IDR 开始。

接收方只处理宿主准入的 UDP 对端。接收器拥有单个有界 PS 组装区和单个
有界 H.264 输出区，支持每帧多个有长度的 PES。借用的 RTP 输入与输出帧
在调用或回调返回时失效。遇到丢包、超限或坏帧丢掉当前单元，等待
下一个完整的 IDR。无跨线程队列；宿主在 BYE 或停止时先撤销 I/O，再释放会话。
此媒体适配器服务实时 H.264；文件模式 muxer/demuxer 的接口和行为保持原样。

ServerRuntime 接入以 H.264 Annex B access unit 和 90 kHz 时间戳为合同。
入站从 UDP owner 同步发布 frame，借用期截止于发布返回。出站由 runtime
owner 写入每个订阅的单帧槽，UDP owner 独占读取槽并复制到 CNet 发送槽。
槽满时返回明确错误并结束该订阅；UDP 暂时缺少发送槽时保留待送帧，继续
推进网络后再尝试。结束订阅并等待 runtime 的回调退出后释放帧槽。

本机测试覆盖 Digest 注册与保活、分页目录、INVITE 到 BYE 的 UDP 视频
收发、ServerRuntime 发布与订阅、丢包恢复和发送容量。FFmpeg 独立验证
PS 解复用，还对 RTP/PS 往返后的真实 H.264 帧做了解码验证。

先按仓库现有方式重新导出媒体依赖 SDK，使 `MEDIA_SLATE_ROOT` 指向包含
`vcpkg_libxml2` 的前缀。可用以下命令验证本模块和相邻 SIP 模块：

```text
slate test --preset release --filter turbo_media_test_gb28181
slate test --preset release --filter turbo_media_test_sip
slate test --preset release --filter turbo_media_test_server_runtime
```

[GB/T 28181-2016 第 9.3 节、附录 C 和附录 K](https://ossrs.io/lts/zh-cn/assets/files/GBT28181-2016-3f992e659a46001a1c89c05db539a5d3.pdf)
描述了实时点播、PS 封装和 `Subject`。
