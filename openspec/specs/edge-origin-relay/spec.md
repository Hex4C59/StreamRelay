# edge-origin-relay Specification

## Purpose

定义 StreamRelay 的 Origin / Edge 双角色部署模型、Edge 按需 HTTP-FLV 回源客户端（手写增量 HTTP/1.1 Chunked 响应与 FLV 解封装）、同流 Singleflight 并发合并、节点并发上限、指数退避与抖动、无人观看宽限期重入与 HLS 租约续期，以及 `relay_generation` 旧代次回调隔离契约。

## Requirements

### Requirement: 手写 HTTP-FLV 客户端响应解析与解封装

Edge 节点 SHALL 使用手写的增量式 HTTP/1.1 响应解析器与 FLV 解封装器消费上游 Origin 的 HTTP-FLV 流，支持任意 TCP 分段与粘包，不得调用外部媒体库或命令行工具。

#### Scenario: AC-01 逐字节分段与粘包解析 HTTP Chunked 响应与 FLV Tag
- **GIVEN** 包含 `HTTP/1.1 200 OK`、`Transfer-Encoding: chunked`、9 字节 FLV 头、`PreviousTagSize0` 及多个 Video / Audio / Script Tag（含 32 位扩展时间戳）的已知字节样本
- **WHEN** 分别按 1 字节分段和整块粘包喂入 `HttpFlvClientDemuxer`
- **THEN** 解析器正确识别状态码 200 与所有 Tag 的类型、完整 32 位时间戳与原始载荷字节
- **AND** 收到 Chunked 终止块 `0\r\n\r\n` 时明确报告正常结束（EOF）

#### Scenario: AC-02 拒绝非 200 响应、非法 FLV 头与超限或畸形分块
- **GIVEN** 返回 `404 Not Found` / `504 Gateway Timeout` 的 HTTP 响应、非法签名 FLV 头、超出 `2 MiB` 上限的 Tag 或畸形 Chunked 长度行
- **WHEN** 喂入 `HttpFlvClientDemuxer`
- **THEN** 解析器立即返回对应错误状态（含 HTTP 状态码或格式错误）且不向媒体层输出损坏的 Tag

### Requirement: 并发请求合并、并发上限与退避抖动

Edge 节点 SHALL 按规范化流键合并同一进程内的并发首次订阅，在源站故障时按单计时器执行带抖动的指数退避，并严格执行节点级回源并发上限。

#### Scenario: AC-03 同流并发首次订阅只触发一次上游建连
- **GIVEN** Edge 节点处于 `Idle` 状态
- **WHEN** 多路并发 HTTP-FLV 或 HLS 订阅几乎同时请求同一流键
- **THEN** 仅触发 1 次上游 `start_pull` 建连请求，所有并发订阅复用同一回源会话与 `relay_generation`
- **AND** 上游就绪并注入配置与 IDR 后，所有等待中的订阅者均能收到完整首帧并进入直播

#### Scenario: AC-04 源站故障时单计时器指数退避加抖动且无并发重复重试
- **GIVEN** 上游 Origin 拒绝连接或返回错误，且本地仍有等待观看的订阅者
- **WHEN** 推进时钟触发多次重试周期并穿插新观众订阅
- **THEN** 每路流至多存在 1 个待重试计时器，重试间隔按指数递增并包含受控抖动，新观众加入不会触发并发重复建连
- **AND** 当所有本地需求归零时，待重试任务与在途建连立即取消，并发配额归还

#### Scenario: AC-05 节点级回源并发上限保护
- **GIVEN** Edge 节点配置最大回源并发上限为 `M`
- **WHEN** 同时有 `M + K` 个不同流键发起首次回源请求
- **THEN** 最多只有 `M` 路触发上游建连，超出的请求被明确拒绝（不泄漏配额）；当已有回源释放后新流可正常获得配额

### Requirement: 无人观看宽限期、HLS 租约续期与旧代次回调隔离

Edge 节点 SHALL 维护无人观看宽限期与 HLS 请求间隙租约，并在所有上游回调中核对 `relay_generation`，防止旧连接事件污染新流。

#### Scenario: AC-06 宽限期内重入复用原连接，宽限到期后上游归零
- **GIVEN** 一路处于 `Live` 状态的回源流，宽限期为 `grace_ms`
- **WHEN** 最后一位 HTTP-FLV 观众断开，在 `grace_ms` 到期前有新观众加入
- **THEN** 宽限计时取消，复用原上游连接与原 `relay_generation`（无新增上游建连）
- **WHEN** 再次无人观看并超过 `grace_ms`
- **THEN** 上游连接被关闭，本地 `StreamHub` 与 `HlsManager` 收到停流通知，活跃上游连接数归零

#### Scenario: AC-07 HLS 请求间隙续期不触发反复断连
- **GIVEN** 一路仅由 HLS 观众拉取的回源流
- **WHEN** 观众在请求 `.m3u8` 与 `.ts` 之间存在小于租约时长的间隔并持续轮询
- **THEN** 每次 `.m3u8` 与 `.ts` 访问均续期 HLS 租约，上游连接保持 `Live` 不中断
- **WHEN** 停止所有 HLS 访问并超过租约 + 宽限期
- **THEN** 上游连接自动关闭并释放资源

#### Scenario: AC-08 注入旧代次迟到回调不污染已重建的流
- **GIVEN** 一路流经历断流并已以新代次 `G2` 重建进入 `Live` 状态
- **WHEN** 显式注入旧代次 `G1` 的迟到 `on_connected`、`on_flv_tag` 或 `on_closed` 回调
- **THEN** 所有旧代次回调被静默忽略，当前 `G2` 流状态、缓存数据与上游连接不受任何影响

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

### Requirement: TLS 保护 Origin–Edge HTTP-FLV 回源

当 Edge 显式启用 TLS 回源时，Edge SHALL 在发送 HTTP 请求和回源票据前完成 TLS 握手与服务端身份校验，并在握手成功后继续使用现有 HTTP-FLV、流键和 Singleflight 契约。

#### Scenario: AC-TLS-01 有效证书下完成鉴权回源
- **GIVEN** Origin 使用受信任证书监听 TLS 回源端口，Edge 配置正确的 CA、服务名和 `relay` 票据，目标流已有配置与 IDR
- **WHEN** 多个观众同时从 Edge 请求同一流的 HTTP-FLV 或 HLS
- **THEN** Edge 先完成 TLS 握手，再发送带 `X-Relay-Token` 的 HTTP-FLV 回源请求，所有观众收到可解码媒体
- **AND** 同一流仍只建立一条上游连接，Origin 侧只看到一次有效回源票据校验

### Requirement: TLS 身份校验失败时拒绝回源

Edge SHALL 校验证书链、有效期和服务名。CA 不可用、证书过期、证书链不受信或服务名不匹配时，Edge MUST 拒绝本次回源并返回不泄露凭据的明确错误。

#### Scenario: AC-TLS-02 证书校验失败不输出媒体
- **GIVEN** Edge 启用 TLS，Origin 分别提供不受信 CA、过期证书或与配置服务名不匹配的证书
- **WHEN** 观众请求对应流的 HTTP-FLV 或 HLS
- **THEN** Edge 不发送 HTTP 请求或 `X-Relay-Token`，本地观众得到 `503 Service Unavailable` 或既有回源失败语义
- **AND** 日志只记录脱敏的 TLS 错误类别，不包含票据、控制令牌或完整请求内容

### Requirement: TLS 配置错误和握手失败禁止明文降级

显式启用 TLS 后，配置加载失败、握手失败或对端中止握手 MUST 结束本次回源，不得自动切换到明文 HTTP，也不得把 TLS 失败伪装成成功的 Origin–Edge 会话。

#### Scenario: AC-TLS-03 TLS 失败不触发明文回源
- **GIVEN** Edge 显式启用 TLS，Origin 仅开放明文 HTTP 或在 TLS 握手阶段主动关闭连接
- **WHEN** 观众请求该流并在失败期间重复建立新连接
- **THEN** Edge 的上游连接尝试全部停留在 TLS 失败路径，不出现明文 HTTP 回源请求
- **AND** 既有 `401`/`403` 回源拒绝冷却与其他网络失败退避语义保持可区分，冷却或退避不得通过明文重试绕过

#### Scenario: AC-TLS-04 TLS 配置错误快速失败
- **GIVEN** 启动参数或环境配置指定不存在、不可读或格式错误的 CA、证书或私钥文件
- **WHEN** 启动 Edge
- **THEN** 服务以非零状态输出 `START_FAILED` 或等价的明确配置错误，不输出 `READY`，不监听可接收观众请求的媒体端口
- **AND** 错误输出不包含私钥内容、票据原文或控制令牌

### Requirement: 回源票据只在加密通道中传输

启用 TLS 回源时，`relay` 票据 MUST 只出现在已建立的加密会话内，日志、启动输出、错误响应和明文探针数据不得包含票据原文。

#### Scenario: AC-TLS-05 传输与日志均不泄露回源票据
- **GIVEN** Edge 使用有效 TLS 配置和票据 `R` 建立回源
- **WHEN** 通过回环抓包、测试传输层和标准输出/标准错误检查回源过程
- **THEN** 抓包中只能观察到 TLS 密文，无法在明文 HTTP 字节中找到 `R`
- **AND** Edge、Origin 和测试进程日志均不包含 `R` 的原文

### Requirement: 未启用 TLS 时保持显式的兼容模式

未启用 TLS 的 Edge SHALL 保留现有可信内网明文 HTTP 回源行为。服务必须能从配置或启动输出明确判断当前回源模式，不得在 TLS 配置缺失时声称已加密。

#### Scenario: AC-TLS-06 明文兼容模式不改变现有回源契约
- **GIVEN** Edge 未配置 TLS，Origin 仅提供现有明文 HTTP-FLV 回源端口
- **WHEN** 多个观众请求同一流并经历宽限期重入与释放
- **THEN** Edge 按现有 Singleflight、旧代次隔离、HLS 租约和宽限期契约完成播放与回源释放
- **AND** 启动输出或诊断状态明确标识未启用 TLS，文档说明该模式只适用于受信任网络
