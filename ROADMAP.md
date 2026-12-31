# StreamRelay 开发路线图

**C4.4～C4.6 已于 2026-12-28 验收并归档。** 见[多流隔离、弱网和四预设报告](docs/rtc-multistream.md)与[归档任务](openspec/changes/archive/2026-12-28-verify-rtc-multistream/tasks.md)。

**首个目标是让 OBS 推一份直播，VLC 和 flv.js 能先后加入，持续看到画面、听到声音。** 先在 Linux 上独立跑通这条链路，再通过 LiveMesh 验证播放地址交接。音视频始终由客户端直连 StreamRelay。

**当前进度（2026-12-26）**　M0 工程基线[已验收](docs/baseline.md)，M1.1 [网络与进程生命周期](openspec/changes/archive/2026-12-21-add-network-lifecycle/tasks.md#验证记录)、M1.2 [RTMP 推流接入](openspec/changes/archive/2026-12-21-add-rtmp-ingest/tasks.md#验证记录)、M1.3 [音视频与中途加入](openspec/changes/archive/2026-12-21-add-media-gop-cache/tasks.md#验证记录)、M1.4 [HTTP-FLV 播放与慢读隔离](openspec/changes/archive/2026-12-22-add-http-flv-playback/tasks.md#验证记录)、M1.5 [真实单路独立验收](docs/m1.5-acceptance.md)（带已知缺口放行，见[归档记录](openspec/changes/archive/2026-12-23-verify-single-stream-playback/tasks.md#验证记录)）、M2.1 [多观众共享与慢读恢复](openspec/changes/archive/2026-12-23-add-pool-and-slow-reader-recovery/tasks.md#验证记录)、M2.2 [HLS 切片与播放](openspec/changes/archive/2026-12-23-add-hls-muxer-and-playback/tasks.md)、M3.1 [边缘按需回源与故障恢复](openspec/changes/archive/2026-12-23-add-edge-origin-relay/tasks.md)与 M3.2 [持续收流容量压测与调优](docs/m3.2-tuning-report.md)（[归档记录](openspec/changes/archive/2026-12-23-add-capacity-loadtest-and-tuning/tasks.md)）均已验收并归档，StreamRelay 独立路线图 M0–M3 全部收官。

**编号约定**　M 表示 Milestone（里程碑），M1.1 是 M1 的第一个子里程碑。两个项目独立编号，跨项目引用时写明项目名，例如 `LiveMesh M2.6b` 和 `StreamRelay M1.1`。

## M0 · 工程基线

- [x] 初始化独立的本地 Git 仓库，核对换行、二进制样本和构建输出的处理。
- [x] 建立 [Spec + TDD 开发制度](docs/development.md)，接入项目级 OpenSpec 2.4.1，复验新工作区的工具恢复和严格校验。
- [x] 验证 Linux 下的 Debug、Release、ASan + UBSan、TSan 和 GoogleTest 环境。四套构建只覆盖同一项启动测试，详见[验证记录](docs/baseline.md)。

## 两个项目怎样配合

| StreamRelay 进度 | StreamRelay 交付内容 | LiveMesh 可并行推进的工作 |
| --- | --- | --- |
| M0 | 工程基线与 Linux 构建、测试预设已完成 | 两项目分别维护工具链和验证记录，不依赖对端即可构建 |
| M1.1 至 M1.3 | 连接、RTMP 接入、媒体与 GOP 缓存已完成 | LiveMesh M2.6b 持久化、M2.6c 单实例恢复已有验收记录；业务恢复不能替代真实媒体票据恢复验证 |
| M1.4 至 M1.5 | HTTP-FLV 与 OBS / VLC / flv.js 独立验收已完成，VLC 首帧保留已知缺口 | LiveMesh C2、C3 与 C1 × C3 地址交接已有验收记录；自研客户端与通用播放器分别留证 |
| M2 至 M3 | 内存复用、HLS、无鉴权回源与容量压测已完成 | LiveMesh M4 双侧容量联测仍按需开展，不从单侧压测推定业务在线容量 |
| 可选媒体鉴权 | 票据登记、状态查询与主动断流已有实现及联调证据，补测与验收记录见[验证记录](docs/media-access-control-verification.md) | 实际支持 `--media-provider=streamrelay`；2026-12-25 已验收，RTC 不在本次范围 |

StreamRelay 独立构建和验收，无需安装 LiveMesh、启动 Go 后台或访问业务数据库。两个项目只通过公开协议和适配器协作。实现细节见[架构设计](ARCHITECTURE.md)。同一工作区可对照 LiveMesh 的[客户端节点](../live-mesh/ROADMAP.md#windows-客户端)、[断线与重启恢复](../live-mesh/ROADMAP.md#m26-断线与重启恢复)和[媒体联调](../live-mesh/ROADMAP.md#媒体联调)。

**当前收尾**　StreamRelay 独立里程碑（M0–M3.2）已有验收归档记录；媒体鉴权改动已于 2026-12-25 验收，补齐边界用例后四套回归各 85/85 通过，鉴权 HLS 已用 VLC 真实播放；详见[验证记录](docs/media-access-control-verification.md#8-鉴权边界测试与修复)。跨机监听、鉴权 Origin–Edge、长时间 / 鉴权模式容量验证和 M1.5 VLC 首帧优化未包含在媒体鉴权验收内；LiveMesh M4 双侧压测按需另定范围。

**补充变更（2026-12-25 已验收并归档）**　`add-rtp-sfu-forwarding` 在 `--control-port` / `--control-token` 与 `--rtc-port` 同时配置时提供最小 RTP/SFU 转发（`HELLO` 票据绑定、PT 96/97 原样扇出、`/control/v1/rtc/sessions` 状态查询、撤销与到期断流）；Linux 四套预设 CTest 各 99/99 通过，并与 LiveMesh 完成真实麦位授权与 RTP 转发联调。现行规格见 [rtp-sfu-forwarding](openspec/specs/rtp-sfu-forwarding/spec.md)，验收记录见[归档变更](openspec/changes/archive/2026-12-25-add-rtp-sfu-forwarding/tasks.md)，不含 ICE/DTLS/SRTP/SDP、混流或转码；RTC 长时容量与多实例部署未验证。

**后续补充变更（2026-12-25 已验收并归档）**　`add-configurable-listen-address`（`--listen` 监听地址、IP/localhost 归一 `__defaultVhost__`、Host 头严格校验，[归档记录](openspec/changes/archive/2026-12-25-add-configurable-listen-address/tasks.md)）与 `add-authenticated-origin-relay`（`relay` 回源票据、`X-Relay-Token`、Edge `--origin-relay-token`、401/403 冷却防打源与冷流结束响应修复，[归档记录](openspec/changes/archive/2026-12-25-add-authenticated-origin-relay/tasks.md)）已于 2026-12-25 验收并同步正式规格，四套 Linux 预设全量 CTest 各 94/94 通过，独立 Release 进程测试全过；验收不包含跨物理机部署与 TLS 加密回源。

**补充变更（2026-12-26 已验收并归档）**　`harden-rtc-session-reliability` 对应 LiveMesh C4.0 的 StreamRelay 侧：按地址索引端点、重复 `HELLO` 幂等、同流键发布接管、`PING`/`PONG`/`TIMEOUT` 保活与空闲 `detach`、登记与撤权并发窗口、空流状态清理与 `--rtc-idle-timeout-ms`；Linux 四套预设 CTest 各 105/105 通过，并与 LiveMesh 适配器变更完成真实进程联调。现行规格见 [rtp-sfu-forwarding](openspec/specs/rtp-sfu-forwarding/spec.md)，验收记录见[归档变更](openspec/changes/archive/2026-12-26-harden-rtc-session-reliability/tasks.md)。

**P0 安全回源与票据生命周期（2026-12-30 已验收并归档）**　归档变更 [`add-secure-relay-ticket-lifecycle`](openspec/changes/archive/2026-12-30-add-secure-relay-ticket-lifecycle/) 已实现 Edge TLS 回源、证书服务名校验、显式 TLS 禁止明文降级、可选票据状态文件、SHA-256 摘要、原子提交、控制面续期和并发撤销恢复。归档后补测修复了 TLS 回源套接字泄漏，Linux 四套预设各通过 120/120。同日单独验收了任务 5.4，两台内网 Linux 主机交换 Origin 和 Edge 角色，均通过 TLS 代理回源、鉴权、断链恢复和空闲释放验证。结果及未测边界见 [P0 验证记录](docs/p0-secure-relay-ticket-lifecycle-verification.md#跨主机-tls-补测)。公网、客户端证书、证书热更新和分布式票据存储仍在本轮验证范围外。

## M1 · OBS 推流到 HTTP-FLV 播放

建议按下列五步推进。每步先写可重复的失败用例，再实现并复跑。协议层使用独立的已知字节样本，手写解析和封装。OBS、VLC 和 flv.js 仅用于互操作验证。

### M1.1 网络与进程生命周期

- [x] 用 Linux C++17 建立主从 Reactor、非阻塞 socket、epoll ET、自定义 Buffer、有界跨线程队列、唤醒与连接超时。将骨架测试换为可控启动、就绪检查和正常停机测试。
- [x] **验收**　用回环回显验证分段到达、粘包、短写、`EAGAIN` 后续传及慢连接隔离。交错执行跨线程关闭、超时取消和 fd 复用，旧回调不能关闭新连接。配置错误或端口占用须非零退出且不报就绪，正常停机后端口可再次绑定。

### M1.2 RTMP 推流接入

- [x] 完成双向握手、Chunk 分拆与重组、控制消息、AMF0 读写和 `connect`、`createStream`、`publish` 应答。按规范化的虚拟主机、应用名和流名确定流键，排除协议后缀、分片编号和临时鉴权参数。同一流键只允许一个发布者。
- [x] **验收**　先用字节样本验证逐字节分段、交错分块、扩展时间戳、截断、异常长度和越序命令。再由 OBS 发布，确认持续收到音视频消息。第二个同键发布者被拒，原发布者不受影响。原发布者断开后可以重推，旧连接清理不能关闭新流。

### M1.3 音视频与中途加入

- [x] 提取 H.264 的 SPS、PPS、NALU 和 AAC 配置及裸帧，生成只读共享的 `MediaPacket`。保存元数据、当前配置、最近的完整 GOP 和当前 GOP 快照，限制缓存字节数与时长。
- [x] **验收**　用已知帧序列核对时间戳、实际 IDR 和音视频配置。中途订阅先取配置，从最新 IDR 读到快照末包 N，再从 N+1 接实时包，无缺失或重复。配置切换、时间线断裂、重新发布和当前组超限时废弃不兼容缓存。没有可解码起点时限时等待。

### M1.4 HTTP-FLV 播放与慢读隔离

- [x] 输出 HTTP Chunked 响应、FLV Header、Script、Video、Audio Tag 和 PreviousTagSize。记录每个连接的发送位置，设置队列硬上限和写超时。
- [x] **验收**　用独立样本核对字节序、长度和时间戳。中途加入能从缓存接上直播。让一位观众停止读取，超过硬上限或写超时只断开该连接，发布者和正常观众继续收发。短写后从原偏移续写，不跳过已发出一部分的数据块。
- [x] **对接资料**　在 [README](README.md) 写明实测版本、启动配置、RTMP 推流与 HTTP-FLV 播放地址的对应样例、支持的编码，以及找不到流、等待超时、重复发布和断流时对端实际看到的结果。

### M1.5 真实单路独立验收

- [x] **播放**　不启动 LiveMesh。OBS 持续推送 H.264/AAC，VLC 和 flv.js 分别验证中途加入、连续播放、主动重连和断流后重新发布。用可辨认的两段画面和声音检查新订阅没有收到旧流内容。
- [x] **首帧**　在局域网已有配置和可解码缓存的热流条件下，建议每种播放器至少重复 30 次。分别统计从发起播放请求到首帧实际显示的耗时，目标 P95 ≤ 500 ms。记录播放器版本、缓冲参数、码率、GOP 间隔、网络往返时间、失败次数和首帧分布。首字节到达仅作诊断，缺少实际显示时间则标为未测。无缓存冷启动和等待首个 IDR 单列。（2026-12-23 已知缺口放行：flv.js P95 `61.70 ms` 通过；VLC `caching=300` P95 `1354.45 ms` 留作已知缺口，详见[验收报告](docs/m1.5-acceptance.md)）

## M2 · 内存复用、慢消费者与 HLS

以 M1.5 的同一条测试流为基线，先复测 HTTP-FLV，再增加 HLS。LiveMesh 可以继续用 HTTP-FLV 联调。需要 HLS 时，另行核对播放列表地址和客户端支持。

### M2.1 多观众共享与慢读恢复

- [x] 引入有界内存池、只读负载引用、分散写及跨线程批量分发。统计每帧负载分配、复制次数和回收延迟。
- [x] 实现高低水位、按 GOP 跳帧、等待 IDR、配置重发和持续阻塞断开。专测 Tag 部分写入时的跳帧。

**验收**　同一帧分发给多个观众时负载副本数不随人数增加。限速观众从可解码 IDR 恢复或被明确断开，正常观众播放连续。断开慢连接后核对在途引用和内存池占用。（2026-12-23 基于四套预设 54/54 与 7/7 进程测试全绿验收归档，见[归档记录](openspec/changes/archive/2026-12-23-add-pool-and-slow-reader-recovery/tasks.md#验证记录)）

### M2.2 HLS 切片与播放

- [x] 手写 Annex B、ADTS、PES、PAT/PMT、PCR 和 188 字节 TS 包，维护 PID 连续计数与时间戳。
- [x] 以 IDR 切片，发布内存 TS 和滑动 M3U8，处理索引更新、分片淘汰及流重启。

**验收**　逐包校验 TS 长度、同步字节、表校验和与时间戳。跨多个播放窗口拉取 HLS，索引指向已发布片段，在途下载不受淘汰影响。同一路推流同时播放 HTTP-FLV 和 HLS，核对两种输出都能跨越一次重新发布，分别记录重连行为。（2026-12-23 基于四套预设 60/60 与 `build/server` 8/8 进程测试全绿验收归档，见[归档记录](openspec/changes/archive/2026-12-23-add-hls-muxer-and-playback/tasks.md)）

## M3 · Edge-Origin 与千级并发

### M3.1 先验证回源归属与故障恢复

- [x] 增加 Origin / Edge 模式和上游地址配置，完成按需回源、上游解封装、本地复用与无人观看超时释放。
- [x] 按流合并并发请求，加入等待期限、回源并发限制、退避和抖动。验证断流、旧回调、宽限期内重入和 HLS 请求间隙。

**验收**　同一 Edge 上同流并发首次订阅只触发一次上游建连。源站故障时无并发重复重试，宽限期内重入复用原连接，无人观看且宽限到期后上游连接归零。单独注入旧代次的回调，不能污染已重建的流。（2026-12-23 基于四套预设 69/69 与 `build/server` 9/9 双进程集成测试全绿验收归档，见[归档记录](openspec/changes/archive/2026-12-23-add-edge-origin-relay/tasks.md)）

### M3.2 再测持续收流容量

- [x] 在 `tools/` 实现可控制并发数、建连速率、消费速度和运行时长的压测工具。覆盖单流多观众、多流分散及慢读场景。
- [x] 输出可复现的调优报告，列出硬件、内核、带宽、构建参数、编码参数、负载模型、命令、瓶颈和优化前后结果。

**验收**　以 1 路推流、至少 1,000 路实际持续读流为目标，先核算出口带宽，再报告稳定连接数、吞吐、CPU、RSS、首帧 P50/P95/P99、断连原因和回源连接数。与 LiveMesh M4 联测时，分别列出业务在线人数、实际收流人数和两侧资源消耗。（2026-12-23 基于四套预设 70/70、`build/server` 9/9 及四组 1,000 路稳态实测全达标验收归档，单流 1,000 路持续出口 `1008.24 Mbps`、RSS 峰值 `13.46 MiB`、TTFF P95 `7.81 ms`、Origin-Edge 回源建连数 `1`，详见 [M3.2 调优报告](docs/m3.2-tuning-report.md) 与[归档记录](openspec/changes/archive/2026-12-23-add-capacity-loadtest-and-tuning/tasks.md)）

## 可选的下游互通验证

**联调现状（2026-12-25 核对）**　StreamRelay M1 已独立通过；LiveMesh 默认保留模拟适配器，也可通过 `--media-provider=streamrelay` 选择真实适配器。LiveMesh C3 与 C1 × C3 已有验收记录，媒体鉴权的真实发布、拉流解码、单观众撤权及整场停流已有技术证据；这不等于所有异常恢复场景和双侧容量均已验收。历史联调与本次补测分开记录，见[验证记录](docs/media-access-control-verification.md)。下表仍作为联合场景核对清单，不代表本轮全部重跑。

| 联合场景 | 操作与可验收的结果 |
| --- | --- |
| 单路播放 | 在隔离环境由 OBS 经 RTMP 推流。通过 LiveMesh 获取 HTTP-FLV 地址，让播放器直连 StreamRelay。核对实际流、首帧、声音和连续播放 |
| 仅业务连接断开 | 保持 OBS 和播放器的媒体连接，单独切断观众的 LiveMesh WebSocket，再按 LiveMesh M2.6a 回房。核对播放器是否连续播放、推流次数与流代次是否保持不变。业务回房和播放器收到画面分别记录 |
| 同场断流重推 | 保持业务场次不变，断开 OBS 后重新发布。StreamRelay 更换流代次，播放器重连后显示新画面。媒体断开不自动关播，媒体重连不创建新场次 |
| 关播后再开 | LiveMesh 结束原场次并创建新 `live_id`。鉴权模式下核对旧发布票据被撤销、媒体实际停流，再以新票据开新流；无鉴权模式仍须另行停推，不能将手动停推视为业务撤权成功。核对新场次映射、新订阅与旧代次隔离 |

**职责边界**　LiveMesh 管理 `room_id`、`live_id`、业务权限和不透明媒体引用。StreamRelay 管理流键、流代次、媒体连接和节点容量。适配器负责关联，业务侧不依赖媒体节点拓扑或内部流键格式。只有地址时，验收范围限于媒体互通，不用地址签发伪造就绪确认。

**媒体鉴权与撤权（已于 2026-12-25 验收）**　可选 `--control-port` / `--control-token` 回环控制接口、不透明票据登记与撤销、真实流状态查询、RTMP/HTTP-FLV/HLS 入口鉴权和按票据断流已实现并完成边界测试、回归及 VLC 鉴权 HLS 互通验证；见[验证记录](docs/media-access-control-verification.md)和[现行规格](openspec/specs/media-access-control/spec.md)。旧场迟到通知由业务侧按 `live_id` 隔离。可选的 [RTP/SFU 转发](openspec/specs/rtp-sfu-forwarding/spec.md)另行验收，不含 ICE/DTLS/SRTP/SDP、混流或转码。

### RTC 后续计划与 LiveMesh C4 联调

[最小转发](openspec/changes/archive/2026-12-25-add-rtp-sfu-forwarding/tasks.md)和[会话与撤权可靠性](openspec/changes/archive/2026-12-26-harden-rtc-session-reliability/tasks.md)均已验收。下表引用 [LiveMesh C4 路线图](../live-mesh/ROADMAP.md#c4-多人连麦)的编号，C4.3 已于 2026-12-26 验收，C4.4 至 C4.6 已于 2026-12-28 验收并归档。新增行为先在本仓库独立定规格、用通用对端验证，再记录联合结果。

| 对应阶段 | StreamRelay 侧计划与验证重点 |
| --- | --- |
| LiveMesh C4.0（已验收，2026-12-26） | 完善 UDP 端点索引、重复 HELLO、保活与空闲清理，区分端点超时和票据失效。验证同键发布冲突、登记与撤权并发、旧代次清理、多流多订阅及长时间运行；重复接入不重复扇出，单端清理不误停其他端 |
| LiveMesh C4.1～C4.2 | 核对 PT 96/97、数据报上限和端点接入约定。以独立样本验证 RTP 原样转发，再与两个 Windows 客户端联调；包计数不能替代远端解码、首帧和声音证据 |
| LiveMesh C4.3（已验收，2026-12-26） | 已在原端口实现 SR 下行、RR/NACK/视频 PLI 上行，按流和端点限额，发布者补发。独立四预设、回环损伤工具与联合证据见[任务记录](openspec/changes/archive/2026-12-26-add-rtc-rtcp-forwarding/tasks.md) |
| LiveMesh C4.4～C4.6（已验收，2026-12-28） | 同 SSRC 四流 16 端点、单票和精确分组撤权通过。独立四预设各 110/110。五端回环核对 12 条订阅、E 普通观看和 16 场释放，实测见[联合验证](docs/rtc-multistream.md#与-livemesh-的联合验证) |

麦位审批和凭据分发归 LiveMesh，编解码、四宫格、设备控制与本地混音归客户端。StreamRelay 不依赖下游用户、房间或席位模型。

## 里程碑交付

按 [README](README.md) 在 Linux 构建并运行 CTest，记录命令、结果、失败原因和未覆盖项。涉及内存生命周期时运行 ASan 与 UBSan，并发改动另建 TSan 构建。长时间压测单独运行。每个里程碑完成后更新实际可用功能、复现命令和已知限制。

将骨架启动、模拟业务、真实独立推拉流、双项目互通及自研客户端实测分别留证。联调记录包含双方版本、环境、实际覆盖的操作和缺失能力。示例和日志不得包含凭据、完整签名地址或原始媒体负载。
