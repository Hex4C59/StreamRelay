# Proposal: add-authenticated-origin-relay (M3 后补充：鉴权 Origin–Edge 回源)

**状态**　Accepted（开发者于 2026-12-25 验收并授权同步正式规格与归档，归档位置 `openspec/changes/archive/2026-12-25-add-authenticated-origin-relay/`）

**前置依赖**　建议在 `add-configurable-listen-address` 之后实施或合并验收（IP 监听与 IP 归一 `__defaultVhost__` 让跨机/跨地址回源流键一致）。两份变更均先在 OpenSpec 保持独立，按开发者确认顺序推进。

## Why

媒体鉴权（`--control-port` / `--control-token`）目前只在单 Origin 验证过。Origin 开启鉴权后，HTTP-FLV 播放请求必须携带绑定该流键且用途为 `watch` 的 `?token=` 票据；而 Edge 的 `TcpHttpFlvUpstream` 发出的回源请求是 `GET /<app>/<stream>.flv`（无票据），因此会被 Origin 以 `403 Forbidden` 拒绝，无法从鉴权 Origin 拉流。

同时需要明确防止两种越权：不能把普通观众的 `watch` 票据当作节点回源凭据（一旦泄漏可冒充边缘节点拉取任意被授权的流并绕过观众级撤权粒度），也不能让回源凭据直接当作观众播放票据使用。此外，若 Origin 明确拒绝回源凭据（403），Edge 现行 `on_upstream_closed` 会对所有失败一律指数退避重试（直到本地需求归零或 5 秒退避封顶后无限循环），在配置错误时造成无意义的周期性打源。排查中还发现：HTTP-FLV 冷流等待者在尚未发出 HTTP 响应头时收到流结束回调（`on_end`），当前实现会直接写裸 Chunked 终止块 `0\r\n\r\n` 而不带 HTTP 状态行，属于协议畸形响应，回源失败场景会直接触发它。

本变更引入独立的第三种票据用途 `relay` 与 Edge 回源凭据参数，打通“鉴权 Origin + 一个或多个 Edge（本地可分别开启或关闭观众鉴权）”的安全分发链路。

## What Changes

1. **新增 `relay` 票据用途（`src/access/control.hpp/.cpp`）**
   - `access::Purpose` 新增 `kRelay`（底层值 `2`）；`POST /control/v1/grants` 的 `purpose` 参数接受 `relay`（`publish`、`watch` 保持原义），未知值仍返回 `400`。
   - `relay` 票据与流键（规范化后的 `<vhost>/<app>/<stream>`）和有效期绑定，遵循与 `watch` 相同的撤销、到期扫描、重复登记不延长有效期、不可复活已撤销票据规则。
   - 用途严格隔离：`relay` 票据不能用于 RTMP `publish`，不能作为观众 `?token=` 用于 HTTP-FLV/HLS 观看；`watch` 票据放在回源头中也不能通过回源校验。
   - `relay` 票据仅被 HTTP-FLV 播放路径接受为回源凭据（HLS 播放列表/分片与 RTMP 入口仍只接受各自用途，保证最小权限）。

2. **Origin 侧回源头校验（`src/protocol/flv/http_session.hpp/.cpp`）**
   - HTTP 请求解析新增可选头 `X-Relay-Token: <票据>`；重复 `X-Relay-Token` 头返回 `400`。
   - Origin 开启媒体鉴权（`grants != nullptr`）时，HTTP-FLV 请求若携带非空 `X-Relay-Token` 且不同时携带 `?token=` 查询票据，则调用 `GrantStore::authorize(..., Purpose::kRelay, ctx)` 校验并登记连接（支持按票据主动撤销断流与到期关闭）。若同时携带 `?token=` 与 `X-Relay-Token`，视为歧义凭据返回 `400 Bad Request` 并关闭连接，不进入订阅也不触发回源。
   - 校验失败（缺失、伪造、错用途、错流键、过期、已撤销）仍返回 `403 Forbidden` 并关闭连接；`X-Relay-Token` 原文不写入日志与错误响应。
   - Origin 未开启媒体鉴权时保持既有开放行为（与现有 `?token=` 在未开鉴权时被忽略一致）。
   - HLS 请求携带 `X-Relay-Token` 不获得豁免（仍按 `watch` 票据规则处理，无有效 `?token=` 时返回 `403`）。

3. **Edge 侧回源凭据配置与请求携带（`src/main.cpp`、`src/cluster/http_flv_upstream.hpp/.cpp`）**
   - 新增 Edge 参数 `--origin-relay-token <票据>`，也可由环境变量 `STREAMRELAY_ORIGIN_RELAY_TOKEN` 提供（与 `--origin-relay-token` 同时给出且值不同时 `START_FAILED` 退出；空字符串报错）。
   - `--origin-relay-token` 仅允许在 `--role edge` 下使用（Origin 模式传入报 `START_FAILED`）；Edge 未提供该参数时保持原有不带回源凭据的请求（用于上游未开鉴权的场景）。
   - Edge 配不配 `--control-port` 与它用什么回源凭据相互独立：Edge 的 `--control-port` 用于登记和校验**本地观众的 `watch` 票据**，`--origin-relay-token` 是 Edge 向 **Origin 出示的回源 `relay` 票据**（登记在 Origin 的控制接口上）。这样“Edge 开鉴权 + Origin 开鉴权”和“Edge 开鉴权 + Origin 只要求回源票据”都能工作，且撤掉某个观众的票据不影响 Edge 回源，撤销回源票据也不会误伤其他节点或普通观众（仅断开对应回源连接及共享该回源的本地播放）。
   - `TcpHttpFlvUpstream` 在回源请求中写入 `X-Relay-Token: <token>` 头；请求路径由 `stream_key` 拆解 `<app>/<stream>` 构造，回源请求 `Host` 头：当流键 `vhost` 为 `__defaultVhost__` 时固定用 `127.0.0.1`（避免 `--origin` 写成域名时把 Origin 端 vhost 带偏），非默认 `vhost` 时用该 `vhost` 作为 `Host` 主机部分（端口仍用 `--origin` 端口），确保 Origin 侧规范化出的流键与回源流键严格一致。
   - `EdgeRelayManager` / `EdgeRelayHooks` 透传失败原因（区分 `AcquireStatus::kUpstreamDenied`），Edge HTTP 会话据此返回明确错误码。

4. **回源被拒（401/403）防重试风暴与冷流等待畸形响应修复**
   - `EdgeRelayManager::on_upstream_closed` 收到上游 `401` / `403` 时不再进入指数退避重试：释放回源并发配额、停止本地 `StreamHub`/`HlsManager` 注入、记录不含凭据的 `upstream_denied` 状态日志，并进入固定冷却窗口 `deny_cooldown`（默认 `3000 ms`，期间新请求被拒绝且**不续期**冷却截止时间）。
   - 冷却窗口内，该流新的 `acquire_flv` / `touch_hls` 立即失败且不发起上游建连：本地 HTTP-FLV 观众立即收到带完整 HTTP 状态行的 `503 Service Unavailable` 并关闭（包括首波尚在冷流等待的观众，见下方 `on_end` 修复），本地 HLS `.m3u8` 返回 `503`（不误报为正常预热循环）。
   - 冷却截止时间到期且回源未处于活动中时（在 `tick` 中判定）清除冷却状态回到正常可重试能力；此后新观众请求可重新尝试一次回源（便于在 Origin 补登记票据后恢复，同时避免冷却期内间歇性新请求反复击穿打源）。
   - 非 401/403 的上游失败（连接拒绝、超时、`404`、`504`、网络断开）保持现有指数退避加抖动与并发合并语义不变。
   - 修复 `HttpFlvSession` 冷流等待者 `on_end`：若 HTTP `200` 响应头尚未发出（仍在等待首个可解码 IDR），不发送裸 `0\r\n\r\n`，而是返回完整的 `503 Service Unavailable` HTTP 响应并 `close_after_flush()`；已发出 `200` 的流仍按原契约发送 `0\r\n\r\n` 干净结束。

## Non-Goals

- 不支持 RTMP 推流侧的节点间回源（Edge 仍通过 HTTP-FLV 拉流）。
- 不支持回源凭据自动向 Origin 控制接口注册/续期（票据仍由控制面或运维脚本通过 Origin 回环控制接口登记，Edge 只持有凭据文本）。因此 `--origin-relay-token` 的有效期上限由票据自身 `expires_at_ms` 决定，票据到期后按 403/到期断流处理。
- 不做 HTTPS/TLS 加密回源（`X-Relay-Token` 是明文 HTTP 头，跨不可信公网部署需外部 TLS 隧道或内网隔离；内网可信链路使用，文档明确写出该边界）。
- 不改 LiveMesh 代码（LiveMesh 只对接 Origin 的观众/主播票据与地址，不感知 Edge 回源票据）。

## Impact

- **对外契约变化**：
  - 控制接口 `purpose` 新增 `relay` 枚举值（向后兼容：`publish`/`watch` 不变，原先传 `relay` 会返回 `400`，现在合法）。
  - 新增可选请求头 `X-Relay-Token` 与 Edge 启动参数 `--origin-relay-token` / 环境变量 `STREAMRELAY_ORIGIN_RELAY_TOKEN`。
  - Edge 在上游返回 401/403 时，本地 FLV/HLS 从原先的“重试至冷流超时 504 / 预热 503”变为立即且明确的 `503 Service Unavailable`（冷却窗口内不后台重试打源），属于错误语义收敛，需在 README 与规格写明。
- **受影响现行规格**：`media-access-control`（修订 `AC-07` 并新增 `AC-10`–`AC-12`）、`edge-origin-relay`（修订 `AC-09` 并新增 `AC-13`–`AC-16`）、`http-flv-playback`（新增 `AC-13` 约束未发头冷流结束返回合法 HTTP `503`）。
- **代码与测试**：`src/access/{control.hpp,control.cpp}`、`src/protocol/flv/{http_session.hpp,http_session.cpp}`、`src/cluster/{edge_relay.hpp,edge_relay.cpp,http_flv_upstream.hpp,http_flv_upstream.cpp}`、`src/main.cpp`、`tests/access_control_test.cpp`、`tests/flv_test.cpp`、`tests/edge_relay_test.cpp`、`tests/access_process_test.py`（或新增独立 `tests/auth_relay_process_test.py` 注册独立 CTest 项）、`README.md`、`ARCHITECTURE.md`、`src/access/AGENTS.md`。
- **验证边界**：独立验收覆盖单 Origin + 单 Edge / 双 Edge 的真实进程回源、票据撤销与到期、防重试风暴与四套 Sanitizer/CTest 回归；跨物理机部署测试与 LiveMesh 端到端重跑不默认包含在本次范围内（单列为未验证项，或在局域网环境可用时单独记录）。
