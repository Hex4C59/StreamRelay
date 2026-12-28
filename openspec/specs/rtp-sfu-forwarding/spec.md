# rtp-sfu-forwarding Specification

## Purpose

定义 StreamRelay 可选最小 RTP/SFU 转发能力（`--rtc-port`）：UDP 入口 `HELLO` 票据绑定、`rtc_publish` / `rtc_listen` 用途隔离、RFC 3550 RTP 边界校验、同流键原样扇出、端点索引与重复 HELLO 幂等、同流键发布接管、`PING`/`PONG`/`KEEPALIVE`/`TIMEOUT` 保活与空闲 `detach`、登记与撤权并发、撤销与到期端点清理、空流状态清理、RTC 会话状态查询、凭据脱敏与精简 RTCP 反馈转发（`AC-RTC-01`～`AC-RTC-17`）。

## Requirements

### Requirement: 可选 RTC UDP 入口与配置

StreamRelay SHALL 仅在同时提供 `--control-port`、`--control-token`（或环境变量）与 `--rtc-port <port>` 时监听 UDP 端口；未提供 `--rtc-port` 时保持原有行为且不监听 UDP。仅提供 `--rtc-port` 而缺少控制参数、端口非法或绑定失败 MUST 以配置错误非零退出且不输出 `READY`。`--rtc-idle-timeout-ms <ms>`（1 至 3600000，默认 30000）仅可与 `--rtc-port` 同时使用，单独提供或取值非法 MUST 以配置错误非零退出且不输出 `READY`。

#### Scenario: AC-RTC-01 可选启用与配置边界
- **GIVEN** StreamRelay 可执行文件与回环空闲端口
- **WHEN** 以 `--rtmp --http-port 0 --control-port <p> --control-token <secret> --rtc-port <u> --rtc-idle-timeout-ms 500` 启动；再以 `--rtmp --rtc-port 0` 单独启动；再分别以缺少 `--rtc-port` 的 `--rtmp --control-port <p> --control-token <secret> --rtc-idle-timeout-ms 500` 与 `--rtmp --control-port <p> --control-token <secret> --rtc-port 0 --rtc-idle-timeout-ms 0` 启动
- **THEN** 首个进程输出含 `rtc.udp://127.0.0.1:<实际端口>` 的 `READY` 行并响应控制接口；其余情况均以非零状态退出，输出不含 `READY`
- **AND** 未传 `--rtc-port` 时既有 Rev 测试行为不变

### Requirement: UDP HELLO 票据鉴权与用途隔离

UDP 端点在接收媒体前 MUST 先收到 `HELLO <stream_key> <token> publish|listen\n` 控制数据报，并通过 `GrantStore::authorize` 校验 `rtc_publish`（`publish`）或 `rtc_listen`（`listen`）用途、流键与有效期；`rtc_publish` / `rtc_listen` MUST 与 `publish` / `watch` / `relay` 用途严格隔离，不可互用。

#### Scenario: AC-RTC-02 票据用途、流键与伪造拒绝
- **GIVEN** 控制接口已登记同一流键的有效 `rtc_publish`、`rtc_listen` 票据，以及 `watch` 用途票据与另一流键的 `rtc_listen` 票据
- **WHEN** 未登记端点的数据报、错用途票据、错流键票据、伪造票据与 `token`/`role` 角色不匹配的 `HELLO` 到达 UDP 端口
- **THEN** 每个未授权端点收到 `HELLO_DENIED\n` 或被静默丢弃，不建立会话、不参与转发
- **AND** 合法 `HELLO` 收到 `HELLO_OK\n`；控制接口对未知 `purpose` 仍返回 `400`

### Requirement: RTP 校验、真实就绪与同键扇出

StreamRelay MUST 仅接受版本 2、PT 96（H.264）或 PT 97（AAC）且固定头、CSRC、扩展与 padding 边界一致的 RFC 3550 包；畸形或越界数据报 MUST 丢弃。发布端真实 RTP 到达后才计为 `receiving`；转发 MUST 原样发送同一流键订阅端的 RTP 字节，不转码、不混流、不改写序列号与时间戳。

#### Scenario: AC-RTC-03 RTP 边界与扇出
- **GIVEN** 同一流键已有合法 `publish` 与 `listen` UDP 会话，另有无关端点
- **WHEN** 发布端发送合法 PT 96/PT 97 RTP 包；随后发送错误版本、CSRC/扩展越界、padding 超限与不支持 PT 的包
- **THEN** 订阅端逐字节收到每个合法 RTP 包，无关端点不收到转发数据；畸形包不增加 `rtp_packets`、不到达订阅端
- **AND** 首个合法包前 `receiving=false`，之后 `receiving=true`

### Requirement: 撤销、到期与端点清理

票据撤销或票据过期 MUST 通过登记时的 `post_task` 立即清理对应 UDP 会话；撤销 `rtc_publish` 停止该流键的扇出，撤销 `rtc_listen` 仅断开目标订阅端，旧端点再次 `HELLO` MUST 得到 `HELLO_DENIED\n`。空闲超时 MUST 只移除端点并 `detach` 票据，不得撤销票据；端点空闲与票据失效的区分见「端点保活与空闲超时」要求。

#### Scenario: AC-RTC-04 撤销与到期断流
- **GIVEN** 发布端与订阅端均已通过 `HELLO` 且正在转发 RTP
- **WHEN** 控制接口先撤销订阅票据，再撤销发布票据；另以短有效期票据建立订阅并等待过期扫描
- **THEN** 撤销订阅后仅该订阅端不再收到转发包，发布端与其他会话不受影响；撤销发布后端点被清除，旧票据重放得到 `HELLO_DENIED\n`
- **AND** 到期票据的端点在扫描后从会话表移除，再用原票据 `HELLO` 得到 `HELLO_DENIED\n`
- **AND** 撤销与票据过期清理不依赖端点空闲超时，空闲超时语义见 AC-RTC-09

### Requirement: RTC 状态查询与凭据脱敏

控制接口 SHALL 提供 `GET /control/v1/rtc/sessions?stream_key=...`，返回 `publishers`、`subscribers`、`receiving`、`generation`、`rtp_packets`、`dropped`；控制接口仍校验 `X-Control-Token`，响应、标准输出/错误与日志 MUST NOT 包含票据原文或令牌。

#### Scenario: AC-RTC-05 状态查询与脱敏
- **GIVEN** 服务开启控制面与 RTC 端口并登记票据
- **WHEN** 发布端发送合法 RTP 后查询 `/control/v1/rtc/sessions`，并检查进程输出与日志
- **THEN** 返回 `200` 且字段与真实会话/包计数一致；缺 `stream_key` 或未启用 RTC 查询返回 `400`
- **AND** 进程输出与日志不含任何登记票据原文或控制令牌

### Requirement: 全量回归与双项目联调

新增行为 MUST 由单元与真实 UDP 进程测试覆盖，并在 Linux 四套构建预设全部通过；StreamRelay MUST 保持独立可部署，不依赖 LiveMesh 源码或数据库。

#### Scenario: AC-RTC-06 四套预设回归
- **GIVEN** Linux 构建环境与 GoogleTest
- **WHEN** 分别按 Debug、Release、ASan+UBSan、TSan 预设构建并运行 CTest
- **THEN** 四套预设全部通过且包含 `rtc_tests`、`rtc_process_lifecycle` 与既有回归项

### Requirement: UDP 端点索引与重复 HELLO 幂等

RTC 服务 SHALL 按 `(ip, port)` 索引端点；已登记端点发送 `(stream_key, token, purpose)` 相同的 `HELLO` MUST 幂等返回 `HELLO_OK\n`，不新增端点或订阅记录、不改变代次与计数、不重复扇出、不额外占用 `max_endpoints`；同址参数不同的 `HELLO` MUST 返回 `HELLO_DENIED\n`。

#### Scenario: AC-RTC-07 重复 HELLO 幂等且不重复扇出
- **GIVEN** 同一流键已登记 `rtc_publish` 与 `rtc_listen` 票据，发布端 P 与订阅端 L 已通过 `HELLO` 且 P 正在转发 RTP，另有无关端点
- **WHEN** L 从同一地址再次发送相同订阅 `HELLO`；P 从同一地址再次发送相同发布 `HELLO`；随后 L 从同一地址发送参数不同的 `HELLO`
- **THEN** 两次重复的同参数 `HELLO` 均收到 `HELLO_OK\n`，`publishers=1`、`subscribers=1`、`generation` 不变；P 发送一个 RTP 包时 L 只收到一次，无关端点不收到
- **AND** 参数不同的 `HELLO` 收到 `HELLO_DENIED\n`，会话与计数不变；重复 `HELLO` 不消耗 `max_endpoints`

### Requirement: 同流键发布冲突与代次接管

同一 `stream_key` 已有发布端时，另一地址以有效 `rtc_publish` 票据通过鉴权 MUST 接管该流：旧发布端点立即移除并停止计数与转发，`generation` 递增、`rtp_packets` 与 `dropped` 归零，订阅端继续接收新代次；旧票据 MUST NOT 被撤销。

#### Scenario: AC-RTC-08 同键发布冲突与代次接管
- **GIVEN** 流键 K 已有发布端 P1 与订阅端 L，P1 已转发并计入 `rtp_packets`
- **WHEN** 另一地址以同一流键的有效 `rtc_publish` 票据发送发布 `HELLO`，随后 P1 与 P2 分别发送 RTP
- **THEN** P2 收到 `HELLO_OK\n`；`publishers=1`，`generation` 大于原值，`rtp_packets` 从 0 重新计数；L 只收到 P2 的包且收不到 P1 的包，P1 不再收到 `KEEPALIVE\n`
- **AND** 原 `rtc_publish` 票据未被撤销，P1 以原票据重新 `HELLO` 可再次接管并产生新代次

### Requirement: 端点保活与空闲超时

已登记端点 SHALL 可发送 `PING\n` 刷新活跃并收到 `PONG\n`，未知地址的 `PING` MUST 静默丢弃；服务端 MUST 按 `keepalive_interval` 向活动端点发送 `KEEPALIVE\n`。超过 `idle_timeout` 未活跃的端点 MUST 被移除并 `detach` 票据而不撤销票据，服务端尽力发送一次 `TIMEOUT\n`，原票据仍可重新 `HELLO`。

#### Scenario: AC-RTC-09 保活、空闲超时与票据失效区分
- **GIVEN** 配置较短 `idle_timeout` 的 RTC 服务，订阅端 L 以有效期较长的 `rtc_listen` 票据建立会话，另有未登记地址 X
- **WHEN** L 按间隔发送 `PING\n`；X 发送 `PING\n`；随后 L 停止发送超过 `idle_timeout`，超时后再用同一票据发送 `HELLO`；另以短有效期票据建立订阅并等待票据过期
- **THEN** L 的 `PING` 收到 `PONG\n`，会话保持并周期收到 `KEEPALIVE\n`；X 的 `PING` 无回复；超时后 `subscribers` 归零且 L 收到一次 `TIMEOUT\n`，票据未被撤销，重新 `HELLO` 得到 `HELLO_OK\n`
- **AND** 票据过期后端点被移除，再用原票据 `HELLO` 得到 `HELLO_DENIED\n`

### Requirement: 登记与撤权并发及撤销后停止转发

`HELLO` 登记 MUST 先在状态表预占端点再调用 `GrantStore::authorize`；授权与撤销交错时 MUST NOT 留下已撤销却活动的端点。撤销返回后该端点 MUST NOT 再转发或接收 RTP，也不得计入会话状态；同址新端点不得被旧端点的迟到移除误删。

#### Scenario: AC-RTC-10 登记与撤权并发
- **GIVEN** 控制面与 RTC 端口已启用，登记可撤销的 `rtc_publish` 与 `rtc_listen` 票据
- **WHEN** 并发循环执行登记、撤销与 `HELLO`/RTP 发送，并在撤销调用返回后立即从原地址发送 RTP 与 `PING\n`
- **THEN** 每次撤销返回后该端点不再转发或接收 RTP、`PING` 无 `PONG\n`，会话状态不再计入；交错的 `HELLO` 只能得到 `HELLO_DENIED\n` 或 `HELLO_OK\n` 且随即随撤销被移除，不残留会话
- **AND** 全部并发结束后 `publishers` 与 `subscribers` 为零，其他流与端点不受影响

### Requirement: 多流多订阅与单端清理隔离

RTC 转发 MUST 按 `stream_key` 隔离，不同流键的发布端与订阅端互不串流。同一 `rtc_listen` 票据可用于多个地址的订阅端，单端空闲超时 MUST 只 `detach` 该连接，不影响其他端点与票据有效性；撤销单张票据 MUST 只清理其登记连接。

#### Scenario: AC-RTC-11 多流多订阅与单端清理隔离
- **GIVEN** 流 K1、K2 各有发布端与订阅端，其中 K1 的两个订阅端 L1、L2 使用同一 `rtc_listen` 票据
- **WHEN** L1 空闲超时；撤销 K1 订阅票据；替换 K2 发布端
- **THEN** L1 超时后 L2 仍持续收到 K1 的 RTP，共享票据仍有效并可重新 `HELLO`；撤销共享票据后 L2 停止收包而 K2 不受影响
- **AND** K1 与 K2 的 RTP 互不串流，K2 发布端替换只影响 K2

### Requirement: 旧代次清理与长时间运行有界

流在无发布端且无订阅端后 MUST 清理其 `streams_` 状态与状态快照，使状态查询返回全零；`generation` MUST 单调递增且不复用；活动端点、流与状态快照数量 MUST 只随活动端点增长，循环创建、替换、撤销与超时后 MUST NOT 累积。

#### Scenario: AC-RTC-12 旧代次清理与长时间运行有界
- **GIVEN** 配置较小 `max_endpoints` 的 RTC 服务
- **WHEN** 串行循环超过 `max_endpoints` 数量轮次，每轮登记票据、`HELLO`、发送 RTP、执行替换、撤销或空闲超时直至该轮端点全部移除，再查询状态与诊断计数；随后以新票据建立新发布端
- **THEN** 每轮结束后该流状态查询返回全零，活动端点与流计数归零且不随轮次增长；新发布端的 `generation` 大于历史全部值且不复用
- **AND** 活动端点达到 `max_endpoints` 时新端点被拒，释放后可再次登记

### Requirement: 新增行为回归与独立验收

新增行为 MUST 由单元与真实 UDP 进程测试覆盖并在 Linux 四套构建预设全部通过；StreamRelay MUST 保持独立可部署，不依赖 LiveMesh 源码或数据库，与 LiveMesh 的联调单独留证。

#### Scenario: AC-RTC-13 独立验收与双项目联调
- **GIVEN** Linux 构建环境与 GoogleTest
- **WHEN** 分别按 Debug、Release、ASan+UBSan、TSan 预设构建并运行 CTest，再与 LiveMesh 适配器变更在真实进程中联调
- **THEN** 四套预设全部通过且包含新增 RTC 单元与进程用例；StreamRelay 独立进程测试不依赖 LiveMesh
- **AND** 双项目联调记录双方版本、实际覆盖与失败原因

### Requirement: 单数据报 RTCP 子集与复用

RTC 服务 SHALL 在原 UDP 端口按未掩码的第二字节识别 RTCP，保留文本控制和 PT 96/97 RTP（含 Marker）。RTCP MUST 为 V=2、P=0、网络字节序、单包且不超过 1200 字节，长度字段加一后乘 4 必须恰等于报文长度。仅允许 SR (PT=200, RC=0, 28 B)、RR (201, RC=1, 32 B)、Generic NACK (205, FMT=1, 12 B 加 1～4 个 4 B PID/BLP，展开总计最多 32 个序号) 与 PLI (206, FMT=1, 12 B)。

#### Scenario: AC-RTC-14 独立样本和边界
- **GIVEN** 四类手工字节样本、Marker 置位的 RTP 和既有 HELLO/PING
- **WHEN** 逐个输入合法包、逐字节截断、错误版本、长度、RC/FMT、padding、未知类型、复合包、超量 NACK 和超长报文
- **THEN** 仅合法 RTCP 解析出正确类型、发送 SSRC 和目标 SSRC；畸形报文不转发、不产生媒体就绪或包计数，RTP 与控制报文不误分类

### Requirement: 已绑定流内的双向反馈

服务 MUST 仅从当前发布端已接收的合法 RTP 获取每种媒体的当前 SSRC。发布者的 SR 必须匹配已知源，原样转发给同流有效订阅端。订阅者的 RR 报告块源和 NACK 的媒体源必须匹配当前音频或视频；PLI 只允许当前视频。反馈 MUST 只发给同流当前发布者。服务 MUST NOT 生成报告、缓存补包或改写报文。

#### Scenario: AC-RTC-15 反馈方向与流隔离
- **GIVEN** 两流可用相同 SSRC，第一流有两个订阅者，另有未登记端点
- **WHEN** 在首个 RTP 前后分别发送 SR、RR、NACK、PLI，穿插错误方向、错目标、音频 PLI，随后由发布者原包重传
- **THEN** 合法包仅正确的目标逐字节收到，其他流、未授权端点和同流其他订阅端收不到反向反馈；RTCP 不改变 `receiving` 和 `rtp_packets`
- **AND** 重传 RTP 按现有同流扇出计数并交给订阅端自行去重

### Requirement: 控制流量和代次有界

服务 SHALL 对可转发 RTCP 按端点、流分别限制每秒 64、128 报，并对每流视频 PLI 限制至少间隔 500 ms，超限丢弃并计数。服务 MUST 在转发前复核当前端点与发布代次，接管清空旧轨绑定及流限额，端点失效即移除其权限与资源。不得持状态锁反向调用票据库。

#### Scenario: AC-RTC-16 限速、接管和失效隔离
- **GIVEN** 多端点、两条流、可控时间和可撤销票据
- **WHEN** 跨限额、连续 PLI，再重复 HELLO、切换到新 SSRC 的发布者、并发撤销、到期或空闲清理
- **THEN** 限额内正常转发、超限计数且后续窗口恢复，重复 HELLO 不重置配额，健康流正常；接管后旧源反馈不交给新发布者，失效端点移除后不再发出或接收新转发，空流不留状态

### Requirement: 独立互通与可重复的损伤验证

服务 MUST 在不引入业务依赖的情况下通过通用对端独立进程测试。回环损伤工具 MUST 独立于服务、固定种子、按来源分离地址、限制队列及端点数，不读取私有字段、不生成媒体、不修改系统网络，退出释放本次资源。

#### Scenario: AC-RTC-17 Linux 单独运行并记录联调边界
- **GIVEN** Linux 四套预设、真实 RTC 进程、通用 UDP 对端及隔离回环端口
- **WHEN** 验证双向反馈及异常，在工具两端验证无损、定向丢包、时延、限带、短断、恢复及清理，再跑全量 CTest
- **THEN** 四套预设均包含且通过新增用例和原有回归，工具按配置注入并输出实际计数，输出不含令牌、接入值或媒体负载
- **AND** 先完成上述独立验证，再与 LiveMesh C4.3 联调，版本、网络条件与结果单独记录，不以包计数推断终端播放

### Requirement: 多流隔离、分组撤权与回收验证

RTC 服务 MUST 按 `stream_key` 隔离发布端和订阅端，即使不同流复用相同 SSRC，也不得串流。撤销单张票据只清理其登记连接；按精确 `scope` 批量撤权只影响该分组。控制面统计 SHALL 区分活动、撤销、到期票据及 RTC 端点数量。回环损伤工具的来源、容量、队列和暂存视频发送必须有界，非阻塞发送遇到暂不可写时可在有限窗口内按队首顺序重试，不得阻塞其他方向或重复计费。

#### Scenario: AC-RTC-18 四流同 SSRC 与精确分组撤权
- **GIVEN** 四个流键各有一个发布端和三个订阅端，跨流视频与音频 SSRC 相同
- **WHEN** 发送 RTP、SR、RR、NACK、PLI，逐张撤销票据后再按精确分组撤权并尝试旧票重放
- **THEN** 每个订阅端只收到对应流和合法方向的逐字节报文，单票只影响目标连接，批量撤权只关闭目标分组，旧票重放被拒，所有端点清理后状态归零

#### Scenario: AC-RTC-19 受控损伤与暂存视频背压

- **GIVEN** 隔离回环代理、有限来源和有序视频队列
- **WHEN** 注入定向丢包、抖动、限带、短断或 1～1000 ms 的视频暂存，且非阻塞发送暂时返回 `EAGAIN`/`EWOULDBLOCK`
- **THEN** 只损伤目标方向，音频、反馈和控制报文直通；到期视频按队首顺序在最多 20 ms 窗口内重试，成功发送不计丢弃，无法恢复的数据报计入实际套接字丢弃，并报告延后次数和最近错误码

### Requirement: 四预设多流回归与联合验收

C4.4～C4.6 新增行为 MUST 通过 Debug、Release、ASan/UBSan 和 TSan 四套 Linux 预设的构建与全量 CTest，并分别保留 StreamRelay 独立证据和 LiveMesh 联合证据。StreamRelay MUST 保持独立可部署，不依赖 LiveMesh 源码、数据库或客户端链接。

#### Scenario: AC-RTC-20 四预设和五端联合回归

- **GIVEN** 隔离网络命名空间、四套构建预设、真实 RTC 进程和五端联合测试环境
- **WHEN** 执行全量 CTest、分组与四流进程用例、损伤工具用例、资源回收和关停用例，再执行 LiveMesh 五端联合场景
- **THEN** 四套 CTest 各 110/110 通过且无 sanitizer 诊断，独立工具和进程用例无跳过；联合场景的 12 条订阅、定向恢复、16/32 场清理和活动端点回零均满足判据，独立与联合结果分开记录
