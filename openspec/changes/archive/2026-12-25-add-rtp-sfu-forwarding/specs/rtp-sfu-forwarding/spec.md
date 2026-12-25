# Spec Delta: rtp-sfu-forwarding

## Purpose

定义 StreamRelay 可选最小 RTP/SFU 转发能力（`--rtc-port`）：UDP 入口 `HELLO` 票据绑定、`rtc_publish` / `rtc_listen` 用途隔离、RFC 3550 RTP 边界校验、同流键原样扇出、撤销与到期端点清理、RTC 会话状态查询与凭据脱敏（`AC-RTC-01`–`AC-RTC-06`）。

## ADDED Requirements

### Requirement: 可选 RTC UDP 入口与配置

StreamRelay SHALL 仅在同时提供 `--control-port`、`--control-token`（或环境变量）与 `--rtc-port <port>` 时监听 UDP 端口；未提供 `--rtc-port` 时保持原有行为且不监听 UDP。仅提供 `--rtc-port` 而缺少控制参数、端口非法或绑定失败 MUST 以配置错误非零退出且不输出 `READY`。

#### Scenario: AC-RTC-01 可选启用与配置边界
- **GIVEN** StreamRelay 可执行文件与回环空闲端口
- **WHEN** 以 `--rtmp --http-port 0 --control-port <p> --control-token <secret> --rtc-port <u>` 启动；再以 `--rtmp --rtc-port 0` 单独启动
- **THEN** 前者输出含 `rtc.udp://127.0.0.1:<实际端口>` 的 `READY` 行并响应控制接口；后者以非零状态退出，输出不含 `READY`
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

撤销或到期 MUST 通过登记时的 `post_task` 立即清理对应 UDP 会话；撤销 `rtc_publish` 停止该流键的扇出，撤销 `rtc_listen` 仅断开目标订阅端，旧端点再次 `HELLO` MUST 得到 `HELLO_DENIED\n`；空闲端点 MUST 在超时后移除。

#### Scenario: AC-RTC-04 撤销与到期断流
- **GIVEN** 发布端与订阅端均已通过 `HELLO` 且正在转发 RTP
- **WHEN** 控制接口先撤销订阅票据，再撤销发布票据；另以短有效期票据建立订阅并等待过期扫描
- **THEN** 撤销订阅后仅该订阅端不再收到转发包，发布端与其他会话不受影响；撤销发布后端点被清除，旧票据重放得到 `HELLO_DENIED\n`
- **AND** 到期票据的端点在扫描后从会话表移除，再用原票据 `HELLO` 得到 `HELLO_DENIED\n`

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
