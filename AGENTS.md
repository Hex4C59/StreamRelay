# StreamRelay 仓库开发约束

适用于整个仓库。开始开发前阅读[开发制度](docs/development.md)、[架构设计](ARCHITECTURE.md)与[路线图](ROADMAP.md)。M0 [工程基线](docs/baseline.md)、M1.1 [网络与进程生命周期](openspec/changes/archive/2026-12-21-add-network-lifecycle/tasks.md#验证记录)、M1.2 [RTMP 推流接入](openspec/changes/archive/2026-12-21-add-rtmp-ingest/tasks.md#验证记录)、M1.3 [音视频与中途加入](openspec/changes/archive/2026-12-21-add-media-gop-cache/tasks.md#验证记录)、M1.4 [HTTP-FLV 播放与慢读隔离](openspec/changes/archive/2026-12-22-add-http-flv-playback/tasks.md#验证记录)、M1.5 [真实单路独立验收](docs/m1.5-acceptance.md)（2026-12-23 带已知缺口放行，[归档记录](openspec/changes/archive/2026-12-23-verify-single-stream-playback/tasks.md#验证记录)）、M2.1 [多观众共享与慢读恢复](openspec/changes/archive/2026-12-23-add-pool-and-slow-reader-recovery/tasks.md#验证记录)、M2.2 [HLS 切片与播放](openspec/changes/archive/2026-12-23-add-hls-muxer-and-playback/tasks.md)、M3.1 [边缘按需回源与故障恢复](openspec/changes/archive/2026-12-23-add-edge-origin-relay/tasks.md)与 M3.2 [持续收流容量压测与调优](docs/m3.2-tuning-report.md)（[归档记录](openspec/changes/archive/2026-12-23-add-capacity-loadtest-and-tuning/tasks.md)）均已验收并归档，StreamRelay 独立里程碑（M0–M3.2）全部收官；当前主程序支持 Origin（`--rtmp` / `--role origin`）与 Edge（`--role edge --origin <host:port>`）双角色部署、HTTP-FLV / 内存 HLS 统一播放、按需回源与千级并发持续分发，见[启动与测试](README.md#在-linux-下编译和运行)。2026-12-25 另已验收并归档可选媒体鉴权（[归档记录](openspec/changes/archive/2026-12-25-add-media-access-control/tasks.md)）、`add-configurable-listen-address`（`--listen <ipv4>` 监听地址与 IP/localhost 归一 `__defaultVhost__`，[归档记录](openspec/changes/archive/2026-12-25-add-configurable-listen-address/tasks.md)）与 `add-authenticated-origin-relay`（`purpose=relay` 回源票据、`X-Relay-Token`、Edge `--origin-relay-token` 与 401/403 冷却，[归档记录](openspec/changes/archive/2026-12-25-add-authenticated-origin-relay/tasks.md)）。2026-12-26 另已验收并归档 `harden-rtc-session-reliability`（C4.0 StreamRelay 侧：按地址索引端点、重复 `HELLO` 幂等、同流键发布接管、`PING`/`PONG`/`TIMEOUT` 保活与空闲 `detach`、登记与撤权并发、空流状态清理与 `--rtc-idle-timeout-ms`，[归档记录](openspec/changes/archive/2026-12-26-harden-rtc-session-reliability/tasks.md)）。

## C4.3 RTC 反馈转发（2026-12-26 已验收）

[RTCP 反馈转发](openspec/changes/archive/2026-12-26-add-rtc-rtcp-forwarding/tasks.md)：`src/rtc/` 按源和代次转发 SR/RR/NACK/PLI，不做补包；`tests/rtc_test.cpp` 与 `tests/rtc_process_test.py` 验证独立字节和通用 UDP 对端。`tools/rtc_impairment.py` 仅在回环测试使用，对应用例 `tests/rtc_impairment_test.py`。不将工具或 LiveMesh 引入服务端构建依赖。见[现行规格](openspec/specs/rtp-sfu-forwarding/spec.md)。

## Spec + TDD

1. 开发者决定目标、优先级、关键取舍和验收结果。Agent 先检查工作区和相关规格，保护已有改动。新功能编码前，一次性提交需求范围、编号验收场景、关键设计和验证计划供开发者确认。确认后自主编写源码、配置、测试和文档，构建、调试、自审。只对超出确认范围的变化重新确认。
2. 使用本仓库的 OpenSpec 2.4.1。在根目录 PowerShell 中执行 `.\.agents\node_modules\.bin\openspec.cmd`，缺失时按[工具恢复步骤](docs/development.md#恢复本地工具)操作。规格及变更只写入本项目的 `openspec/`。跨项目引用带项目名和里程碑编号。
3. 每个新行为或缺陷先编写和运行失败测试，确认原因后再最小实现，重构后回归。禁止削弱断言。优先迁移全部调用方并清理旧实现。仅为明确的对外契约保留兼容行为。跨模块或跨进程改动按[可运行闭环切片](docs/development.md#跨模块变更按可运行闭环切分)：尽早跑独立的真实小闭环，关键接线先补确定性管线快测，文档随片更新；完整回归最后单独执行。
4. 按验收编号记录结果和未验证项，技术验证通过后保留本地改动。只有开发者明确验收后才同步正式规格并归档。未经明确授权，不提交、推送、合并、部署或进行破坏性操作。

## 与 LiveMesh 协作

**默认独立开发。** StreamRelay 是面向通用客户端的 Linux C++17 流媒体服务器。按本项目路线图独立构建和验收，M1 的 OBS 推流、VLC 和 flv.js 播放已有独立验收记录。不得要求安装 LiveMesh、启动 Go 控制面或接入其业务数据库。后续扩展仍须按 Spec + TDD 单独确认范围。

**联合使用时，StreamRelay 是可独立部署的上游媒体服务。** 服务端推拉流、缓存、订阅、分发、回源及媒体节点选择和容量管理归媒体侧。LiveMesh 只管理房间、场次、业务授权、麦位审批和互动。客户端直连媒体服务，业务后台通过适配器使用公开能力。禁止依赖下游的房间模型、内部 RPC、源代码或在线状态。

- SFU、RTP/RTCP 服务端转发、混流和转码均属媒体服务职责。最小 RTP 原样转发已有 [rtp-sfu-forwarding](openspec/specs/rtp-sfu-forwarding/spec.md) 实现与验收；后续加固见 [RTC 后续计划](ROADMAP.md#rtc-后续计划与-livemesh-c4-联调)。完整 WebRTC、混流和转码另行评估，不在 LiveMesh 补建媒体服务器。

- 单主播单路直播已有独立验证与 LiveMesh 联调记录：客户端通过 RTMP 推送 H.264/AAC，经业务适配器获取接入信息后直连 StreamRelay 播放 HTTP-FLV。HLS 与无鉴权边缘回源已有 M2、M3 独立验收记录；媒体鉴权的补充回归、历史联调范围及验收记录见[验证记录](docs/media-access-control-verification.md)。不同模式的结果不得相互替代。
- 流键由规范化的虚拟主机、应用名、流名组成，排除协议后缀、分片编号和临时鉴权参数。StreamRelay 管理重新发布和回源重建的流代次。LiveMesh 通过适配器关联场次与媒体引用。StreamRelay 无需识别业务房间或场次。断流不直接决定业务关播，旧流事件不得影响新场次。

### 跨项目变更

1. 涉及联调或影响下游的接口时，查阅同级项目 `../live-mesh/AGENTS.md` 及其 `README.md`、`ARCHITECTURE.md`、`ROADMAP.md`，核对实际消费方式。路径仅供定位，缺少对端时继续本地工作并标注未验证项。禁止跨目录引用源码、构建产物或共享内部表。
2. 本项目维护媒体协议、地址格式、流键、错误语义与兼容性说明。新增鉴权、流状态通知或停流接口须先说明通用需求、失败行为和兼容方案，未实现前不得向下游承诺可用。保留无 LiveMesh 的独立工作模式。
3. 只在任务范围内修改对应项目。接口变化记录兼容版本、迁移方式和下游待办，双项目任务同步双方相关说明。进入 LiveMesh 时读取并遵守该仓库现行协作制度，开发与提交授权按项目分别核对。
4. 分开报告独立验收与联合验收，注明双方版本、实际验证范围及失败原因。启动测试、模拟测试、真实推拉流分别记录。

## 代码与构建

- 目标平台为 Linux，使用 C++17 和 CMake。构建目录与源码分离。在 WSL 先 `export CACHE_ROOT=/mnt/e/Cache`，预设输出 `$CACHE_ROOT/Build/StreamRelay/<配置>`，独立服务输出 `$CACHE_ROOT/Build/StreamRelay/server`，详见 [README](README.md#在-linux-下编译和运行)。源文件显式加入目标，编译选项按目标设置，禁止全局关闭警告。
- 每层二进制协议必须自行解析和封装。禁止通过 FFmpeg 命令行、libav*、外部 RTMP 或流媒体库实现业务。OBS、VLC、flv.js 只用作互操作客户端。
- 使用 UTF-8、LF、4 空格缩进。类型用 PascalCase，函数、变量和文件用 snake_case，常量用 kPascalCase。头文件自包含，不在头文件引入全局 using namespace。
- 优先平坦控制流和提前返回。禁止无意义的单行转发、预设多层继承和没有实际使用方的通用框架。注释说明所有权、字节序、状态约束或异常原因。
- 关键路径 Fail-Fast。配置错误、监听失败和初始化失败必须给出原因并以非零状态退出。非法输入终止对应请求或连接，不能让单个客户端终止进程。禁止吞错、静默改用默认参数或无限重试。
- 解析前检查剩余长度、整数溢出、嵌套深度和资源上限。按字段显式读写端序，禁止把网络缓冲区强转为宿主结构体。数据不完整保留状态等待续读，格式错误明确返回失败。

## 目录与依赖

| 路径 | 允许的职责 | 禁止越界 |
| --- | --- | --- |
| `src/main.cpp` | 启动、装配与停机 | 协议状态机和分发逻辑 |
| `src/net/` | socket、Reactor、Buffer、定时器 | 理解流键、编码或协议命令 |
| `src/access/` | 可选媒体鉴权票据存储、回环控制接口与流状态查询 | 协议状态机、业务房间或场次模型 |
| `src/rtc/` | 可选最小 RTP/SFU 转发、UDP 端点票据鉴权与同键扇出 | 业务房间、混流、转码或 ICE/DTLS/SRTP |
| `src/protocol/rtmp/` | 握手、分块、命令和媒体接入 | 管理观众列表或 GOP |
| `src/media/` | MediaPacket、缓存、订阅、内存池及跳帧决策 | 直接操作 fd、解析 RTMP 或生成协议包 |
| `src/protocol/flv/` | HTTP-FLV 封装、解封装和安全发送边界 | 决定回源重试或管理共享流状态 |
| `src/protocol/hls/` | MPEG-TS、内存切片和索引 | 修改共享原始帧 |
| `src/cluster/` | 回源状态、请求合并与生命周期 | 复制协议编解码器 |
| `tests/` | 单元、集成、协议样本与回归测试 | 依赖公网或生产密钥 |
| `configs/` | 可复现的配置示例 | 存放真实凭据 |
| `tools/` | 准备测试依赖、压测和分析 | 被服务端运行时依赖 |
| `docs/` | 开发制度、工程基线与架构图 | 把计划写成已验证能力 |
| `openspec/` | 本项目的工作流配置、活动变更、现行规格和历史归档 | 引用下游内部实现作为验收依据 |
| `.agents/` | 版本库保存 npm 依赖清单和锁文件，本地恢复 CLI 和技能 | 依赖其他项目的工具目录 |

## 资源与并发

- 使用 RAII 管理 fd、内存和锁。默认值语义或唯一所有权，裸指针和视图只借用，禁止跨异步边界保存无所有者的视图。
- 共享媒体负载发布后不可变。禁止逐观众复制完整负载，最后一个持有者释放前不得复用池内存。避免连接、订阅与回调形成引用环。
- 连接由所属 Reactor 独占，流状态由流所属线程串行修改。跨线程只传有生命周期保障的消息，回调检查代次。事件线程不得阻塞等待读写、DNS 或其他线程。
- 缓冲区、缓存、任务队列、发送队列和内存池必须有界。记录拒绝、超时和断开原因。禁止随机丢弃依赖帧、截断已开始发送的协议单元或让慢观众阻塞发布者。
- 日志不得包含凭据、完整带签名 URL 或原始媒体负载。

## 测试与交付

1. 每次改动按 [README](README.md#在-linux-下编译和运行) 在 Linux 构建并运行 CTest，报告实际执行的命令、结果和未覆盖项。新增行为必须有自动化测试，修复缺陷要补回归用例。预期运行的测试数为零时按验证失败处理。
2. 协议测试使用独立的已知字节样本校验输入与输出，覆盖逐字节分段、粘包、截断、异常长度、非法顺序和时间戳边界。仅做自身编解码往返不足以验收。
3. 网络与并发测试覆盖 EAGAIN、短写、连接复用、超时取消、跨线程关闭和回源竞争。媒体测试覆盖 IDR 边界、配置切换、缓存到实时的无缝交接与慢读限额。
4. 涉及内存生命周期时运行 ASan 与 UBSan，涉及并发时另建 TSan 构建单独运行。长时间压测与常规 CTest 分开执行。
5. 变更协议、配置、启动命令或线程归属时同步更新文档。性能结论必须提供相同负载下的测量条件、指标及复现步骤。
