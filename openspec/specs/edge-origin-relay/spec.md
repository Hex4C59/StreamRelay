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

主程序 SHALL 支持 Origin 与 Edge 两种明确角色，并在严格校验与多套编译预设下通过端到端回归测试。

#### Scenario: AC-09 Origin / Edge 命令行契约与 Fail-Fast 校验
- **GIVEN** 主程序 `streamrelay`
- **WHEN** 使用 `--role edge --origin 127.0.0.1:<port> --http-port 0` 启动
- **THEN** 仅监听 HTTP 播放端口并输出带 HTTP 回环地址与端口的唯一 `READY` 行，收到 SIGTERM 后干净退出且退出码为 0
- **WHEN** Edge 模式缺失 `--origin`、传入非法地址或与 `--rtmp` 冲突
- **THEN** 输出 `START_FAILED` 并以非零退出码立即退出；既有 `--rtmp` Origin 模式保持完全兼容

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
