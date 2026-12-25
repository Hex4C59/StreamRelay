# Spec Delta: edge-origin-relay

## Purpose

扩展边缘回源：Edge 可配置回源专用票据并通过 `X-Relay-Token` 携带，上游 401/403 拒绝时不重试打源并向本地观众返回明确错误，冷流未发头即结束时返回合法 HTTP 状态行。

## MODIFIED Requirements

### Requirement: Origin / Edge 启动模式与端到端回源验证

主程序 SHALL 支持 Origin 与 Edge 两种明确角色，并在严格校验与多套编译预设下通过端到端回归测试。Edge 可通过 `--origin-relay-token`（或 `STREAMRELAY_ORIGIN_RELAY_TOKEN`）配置上游回源凭据；该参数仅允许在 Edge 模式出现，Origin 模式携带该参数 MUST 以 `START_FAILED` 非零退出。

#### Scenario: AC-09 Origin / Edge 命令行契约与 Fail-Fast 校验
- **GIVEN** 主程序 `streamrelay`
- **WHEN** 使用 `--role edge --origin 127.0.0.1:<port> --http-port 0` 启动
- **THEN** 仅监听 HTTP 播放端口并输出带 HTTP 回环地址与端口的唯一 `READY` 行，收到 SIGTERM 后干净退出且退出码为 0
- **WHEN** Edge 模式缺失 `--origin`、传入非法地址、与 `--rtmp` 冲突，或在 Edge 同时提供 `--origin-relay-token` 与不一致的 `STREAMRELAY_ORIGIN_RELAY_TOKEN`、提供空的回源 token，或在 Origin（`--rtmp` / `--role origin`）模式传入 `--origin-relay-token`
- **THEN** 输出 `START_FAILED` 并以非零退出码立即退出，错误信息不包含 token 值本身；既有 `--rtmp` Origin 模式与未提供回源 token 的 Edge 模式保持兼容

#### Scenario: AC-10 真实 Origin + Edge 双进程同流并发拉取与回源释放
- **GIVEN** 本地启动一个 Origin 进程和一个指向该 Origin 的 Edge 进程，测试推流端向 Origin 持续推送 H.264/AAC 流
- **WHEN** 多个观众同时向 Edge 请求同一流的 HTTP-FLV 与 HLS（`.m3u8` + `.ts`）
- **THEN** Origin 仅收到 1 条来自 Edge 的 HTTP-FLV 回源连接，Edge 端所有 HTTP-FLV 与 HLS 观众均正常收到可解码数据
- **AND** 所有 Edge 观众断开后，宽限期内重入复用原连接；全部断开并超过宽限期后，Edge 主动关闭对 Origin 的上游连接

#### Scenario: AC-11 四套预设全量回归与零 Sanitizer 报错
- **GIVEN** 在 WSL2 Linux 下使用 `debug`、`release`、`asan-ubsan`、`tsan` 四套 CMake 预设及 `build/server` 独立构建
- **WHEN** 执行全量 CTest（含新增 `edge_relay_tests` 与 `process_lifecycle`）
- **THEN** 全部测试 100% 通过，无新增编译告警，ASan/UBSan/TSan 零报错

#### Scenario: AC-12 文档与 OpenSpec 严格校验同步
- **GIVEN** M3.1 全部实现与测试通过
- **WHEN** 更新 `README.md` 并执行 `openspec validate add-edge-origin-relay --strict`
- **THEN** 文档完整覆盖 Origin/Edge 启动参数、回源行为与新测试目标，OpenSpec 严格校验通过

## ADDED Requirements

### Requirement: 鉴权 Origin–Edge 凭据回源与请求构造

开启鉴权的 Origin 上，持有有效 `relay` 票据的 Edge 通过 HTTP-FLV 回源拉流时 SHALL 在请求中携带 `X-Relay-Token: <relay 票据>`，使 Origin 解析出的流键与 Edge 本地订阅流键一致。Edge 本地可独立开启或关闭观众 `watch` 票据鉴权，本地观众票据与回源票据互不影响。

#### Scenario: AC-13 鉴权 Origin 与鉴权/非鉴权 Edge 端到端回源成功
- **GIVEN** Origin 开启 `--control-port` / `--control-token` 鉴权，已登记流 `__defaultVhost__/live/authrelay` 的有效 `publish` 票据并推流就绪，以及有效 `relay` 票据 `R` 与有效 `watch` 票据 `W_origin`
- **WHEN** 分别启动：
  1. 未开本地观众鉴权、带 `--origin-relay-token R` 的 Edge E1；
  2. 开启本地观众鉴权（独立 `--control-port`）、带 `--origin-relay-token R` 的 Edge E2，并在 E2 本地登记 `watch` 票据 `W_edge`（`W_origin` 不在 E2 登记）；
  观众从 E1 拉 HTTP-FLV 与 HLS，从 E2 分别带 `?token=W_edge` 与不带票据拉 HTTP-FLV / HLS；同时直接从 Origin 用 `?token=W_origin` 拉流
- **THEN** E1 的 FLV 和 HLS 观众均能收到可解码媒体；E2 持 `W_edge` 的 FLV 和 HLS 观众能收到媒体，不带票据或持 `W_origin`（未在 E2 登记）的观众在 E2 收到 `403`；Origin 直连持 `W_origin` 的观众正常播放
- **AND** 当 E1/E2 各有多个并发观众（FLV + HLS 混合）时，每个 Edge 对 Origin 的同一流回源连接数为 `1`（按 Origin 控制接口 `subscribers` 或连接计数核对，且不受 E2 本地 `403` 拒绝请求影响）
- **AND** 所有进程标准输出/标准错误均不包含 `R`、`W_edge` 或 `W_origin` 原文

#### Scenario: AC-14 回源请求 Host 与流键 vhost 一致
- **GIVEN** 单元测试中检查 `TcpHttpFlvUpstream`（或回源请求构造函数）生成的 HTTP 请求文本
- **WHEN** 分别以流键 `__defaultVhost__/live/demo` 与 `live.example.com/live/demo` 发起 `start_pull`（`--origin` 主机为 IP 或域名）
- **THEN** 请求目标均为 `/live/demo.flv`，路径中不携带 `?token=`
- **AND** 当流键 `vhost` 为 `__defaultVhost__` 时请求 `Host` 头解析出的规范化流键为 `__defaultVhost__/live/demo`（不随 `--origin` 写域名而变成域名 vhost）；当流键 `vhost` 为 `live.example.com` 时 `Host` 头规范化出的流键为 `live.example.com/live/demo`；配置了回源 token 时请求包含唯一 `X-Relay-Token` 头

### Requirement: 回源 401/403 拒绝防重试与冷流结束协议完整性

Edge SHALL 在上游返回 `401` 或 `403` 时判定回源凭据被拒绝，停止本次回源并进入固定冷却窗口（`deny_cooldown`，默认 `3000 ms`，冷却期内的被拒请求不延长冷却截止时间）的无后台重试状态；冷却截止后清除拒绝状态以允许重新尝试一次回源。HTTP-FLV 冷流等待者在收到 HTTP 响应头之前被结束订阅时，MUST 收到带状态行的完整 HTTP 错误响应而非裸 Chunked 终止块。

#### Scenario: AC-15 回源 403 冷却期内不打源且冷却结束补票后可恢复
- **GIVEN** 开启鉴权的 Origin 起初未登记 Edge 配置的 `--origin-relay-token BadR`（默认回源拒绝冷却 `deny_cooldown = 3000 ms`，Edge 的 `base_backoff` 设小如 `100 ms` 以便观察是否错误进入退避重试）
- **WHEN** 多名观众几乎同时请求 Edge 上同一流的 HTTP-FLV（或 `.m3u8`）
- **THEN** Edge 对该流的首次上游尝试收到 `403` 后，立即向所有并发等待的 HTTP-FLV 观众返回带完整 HTTP 状态行的 `503 Service Unavailable` 并关闭连接（不是裸 `0\r\n\r\n`，也不空等 5 秒到 `504`），随后的 HLS 请求也得到明确 `503`
- **AND** 自收到 `403` 起的长达 `1500 ms` 观察窗内，持续每 `100 ms` 以新连接请求一次该流，Edge 收到的这些请求均快速返回 `503`，且 Origin 收到的来自该 Edge 的上游 HTTP 回源请求总数严格为 `1`（与 Edge `EDGE_RELAY_START` 行数一致，无在途上游连接，日志不含凭据原文）
- **AND** 在 Origin 控制接口首次为同一票据文本 `BadR` 登记有效 `relay` 票据后，待距首次 `403` 超过 `3000 ms` 冷却截止时间且 Edge `tick` 清除冷却状态（本地已无在途拉流），新观众再次请求 Edge 时只需 `1` 次新的上游尝试即可收到 `200 OK` 并成功拉到流

#### Scenario: AC-16 非鉴权失败的退避与冷流畸形响应回归
- **GIVEN** Edge 未提供回源 token（或提供了但 Origin 未开鉴权/Origin 网络不可达/流不存在返回 `404` 或 `504`），以及直接对 `HttpFlvSession` 做单元级冷流等待测试
- **WHEN** 上游返回 `404` / `504` 或 TCP 连接被拒绝且本地仍有需求；另构造单元用例：冷流已订阅但未就绪时先触发流结束（`on_end`）路径、或普通 Origin 推流开始后立刻断流（观众尚在冷流等待）
- **THEN** 对 `404`/`504`/连接失败的回源仍按原有单计时器指数退避加抖动重试（不进入 `upstream_denied` 永久拒绝），需求归零时取消重试
- **AND** 所有“尚未发出 `200 OK` 即被 `on_end` 结束”的 HTTP-FLV 会话输出均以 `HTTP/1.1 ` 开头并含完整 `\r\n\r\n` 头结束符（`503 Service Unavailable`）及干净关闭，不出现以 `0\r\n\r\n` 开头的裸块响应
- **AND** 已通过 `200 OK` 正常输出媒体的订阅在发布者停止时仍收到原契约的 Chunked 终止块 `0\r\n\r\n`（不回归破坏 `http-flv-playback` 断流契约）
