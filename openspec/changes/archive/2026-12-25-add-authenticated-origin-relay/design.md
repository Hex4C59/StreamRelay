# Design: add-authenticated-origin-relay

## 1. 核心问题与设计约束

1. **为什么不用 `watch` 票据做回源？**
   - 权限耦合：如果 Edge 拿一个 `watch` 票据回源，撤销该票据会同时掐断凭此票据直连 Origin 的普通观众；反过来普通观众票据到期（如 LiveMesh 默认 10 分钟 TTL）会直接打断 Edge 上所有共享该回源的观众。
   - 泄露面：回源连接是长期存活的一条上游 TCP，把普通用户票据放在节点间链路上扩大了凭证用途。新增 `Purpose::kRelay` 后，`watch` 不能回源、`relay` 不能直连观众拉流（`?token=`）也不能推流。
   - 凭据生命周期：Edge 的 `--origin-relay-token` 是“节点凭据”，由运维/控制面在 Origin 上登记较长的 TTL（如数小时），与单个观众的短期票据解耦。撤销回源票据只会断开该回源链路（该 Edge 上共享它的观众流结束/503），不影响直连 Origin 的观众或其他持不同回源票据的 Edge。

2. **Edge 本地鉴权与上游回源鉴权是正交的**
   - `--control-port` / `--control-token` 在 Edge 上开启时，Edge 的 `HttpFlvSession` 用本地 `GrantStore` 校验观众的 `?token=`（`watch`）。这与 Edge 向 Origin 出示什么凭据无关。
   - 因此四种组合都天然支持，无需特殊分支：
     - Origin 无鉴权 + Edge 无回源 token（现状）；
     - Origin 鉴权 + Edge 带 `--origin-relay-token`、Edge 本地不开观众鉴权（内网边缘透明分发）；
     - Origin 鉴权 + Edge 带 `--origin-relay-token`、Edge 本地也开观众鉴权（端到端都要求授权，且两侧票据命名空间独立）；
     - Origin 无鉴权 + Edge 带 `--origin-relay-token`：Origin 未开鉴权时忽略 `X-Relay-Token`（与忽略 `?token=` 一致），Edge 本地仍可要求观众持 `watch` 票据。

## 2. 协议与参数细节

### 2.1 `Purpose` 与控制接口
- `enum class Purpose : std::uint8_t { kPublish = 0, kWatch = 1, kRelay = 2 };`
- `ControlServer::handle_client` 的 `/control/v1/grants` 分支：`publish` → `kPublish`，`watch` → `kWatch`，`relay` → `kRelay`，其余 `valid = false`（返回 400）。`GrantStore` 内部逻辑（哈希索引、FNV-1a、撤销保留至原到期时间、连接 `post_task` 关闭）完全复用，无需改动哈希或结构。

### 2.2 HTTP 头解析与 `HttpFlvSession::authorize`
- `HttpRequest` 结构新增 `std::string relay_token; bool has_relay_token = false;`（区分“未携带”与“携带空值”；携带空值 `X-Relay-Token: ` 按无效凭据返回 403，不当作未携带放行）。
- `HttpRequestParser`：
  - 已有 `Host` 校验基础上，对 `x-relay-token`（trim 后）：重复出现返回 `kError`；值含空格、控制字符、`@` 等非法字符时不在解析器拒绝（交由 `GrantStore` 校验失败返回 403），但 `token.size() > 256` 时直接返回 `kError`（400）防止异常长度头膨胀（头总上限仍为 8 KiB）。
- `HttpFlvSession` 改造点：当前 `authorize(target, stream_key, sink)` 只接收 `target` 字符串。改为接收 `const HttpRequest& req`（三个调用点：FLV、HLS playlist、HLS segment 都已有 `req` 或 `req.target`；segment 处理里也有 `req`），内部：
  - `if (!grants_) return true;`（未开鉴权保持开放，兼容既有单元测试直接构造无 `grants` 的 `HttpFlvSession`）。
  - `const auto query_token = access::token_from_query(req.target);`
  - 若是 FLV 请求（新增布尔参数 `allow_relay_header` 或拆成 `authorize_flv` / `authorize_watch`）：
    - `if (req.has_relay_token) { if (!query_token.empty() || req.relay_token.empty()) { send 400; return false; } if (!grants_->authorize(req.relay_token, stream_key, Purpose::kRelay, ctx_)) { send 403; return false; } watch_token_ = req.relay_token; return true; }`（把 `watch_token_` 字段重命名为 `bound_token_` 或保留名称统一在 `on_close`/`unsubscribe` 时 `grants_->detach(bound_token_, ctx_.connection_id)`，确保回源票据的连接也能在断开时解绑、`revoke` 时按票据找到连接）。
    - 无 `X-Relay-Token` 时走原 `watch` 逻辑。
  - HLS playlist / segment 一律走 `watch` 逻辑；若携带了 `X-Relay-Token` 且没有有效 `watch` `?token=`，自然 `authorize` 失败返回 403（满足 AC-10 中 `X-Relay-Token` 不能用于 HLS）；若 HLS 同时携带了有效 `?token=W` 和 `X-Relay-Token`，为最小惊讶与安全一致，HLS 只要看到 `has_relay_token` 也返回 `400`（避免歧义头进入非回源路径）。在 `handle_hls_playlist` / `handle_hls_segment` 开头检查 `req.has_relay_token` → `400` 即可，清晰且覆盖所有 HLS 分支。
- 日志脱敏：所有新增 `fprintf(stderr, ...)` 只打印 `key`、`gen`、状态或 HTTP status 码，绝不打印 `relay_token` 或 `request` 原文。另外 `TcpHttpFlvUpstream` 的 `session->request` 含 `X-Relay-Token`，不能在任何日志中输出该字符串；`PullSession` 析构后 `request` 字符串随内存释放（可在 close 时主动 `session->request.clear()` 缩小驻留窗口）。

### 2.3 Edge 参数与上游请求构造
- `main.cpp` 新增 `--origin-relay-token`：
  - 加入合法 key 白名单与 `seen` 去重。
  - Edge 模式：值取自参数，若未给参数但 `STREAMRELAY_ORIGIN_RELAY_TOKEN` 非空则取自环境变量；若两者同时存在且不相等 → 抛错（报“conflicting origin relay token”，不带值）。trim 后若为空（空字符串显式传入）→ 抛错。
  - Origin 模式：若传了 `--origin-relay-token` 或设置了非空环境变量 `STREAMRELAY_ORIGIN_RELAY_TOKEN` → 抛错 `origin relay token requires --role edge`（避免运维把凭据配错进程以为生效了；环境变量若担心误伤默认 shell 环境，则仅 CLI 参数在 Origin 报错、环境变量在 Origin 非空时也报错更 Fail-Fast，采用两者都在 Origin 报错，文档写清楚）。
  - `EdgeRelayConfig` 新增 `std::string origin_relay_token;`（`EdgeRelayConfig` 已集中装配回源参数，传给 `TcpHttpFlvUpstream` 构造函数第二参数 `std::string relay_token = {}` 即可，`EdgeRelayManager` 不碰凭据文本；或把 `relay_token` 放进 `EdgeRelayConfig` 同时传给 `TcpHttpFlvUpstream`，二选一：直接传给 `TcpHttpFlvUpstream` 构造函数最干净，`EdgeRelayConfig` 不加凭据字段以免进入单测内存状态转储）。
- 回源请求文本生成抽成内部纯函数 `build_upstream_http_request(origin_host, origin_port, stream_key, relay_token, out_req)`（放在 `http_flv_upstream.cpp` 匿名命名空间，声明一个供测试验证的头文件级辅助函数如 `build_relay_request_target_and_host` 或直接通过本地回环 TCP 监听桩捕获 `TcpHttpFlvUpstream` 实际发出的请求字节来断言——**优先用真实 socket 捕获测试**，不暴露纯内部函数到头文件，更符合“独立观测真实字节”的测试原则）。
  - `build_flv_request_path(stream_key)` 保持输出 `/<app>/<stream>.flv`。
  - Host 构造：解析 `stream_key` 第一个 `/` 前的 `vhost`：
    - 若 `vhost == "__defaultVhost__"`：`Host: 127.0.0.1:<origin_port>`（固定 `127.0.0.1`，让 Origin 无论监听哪个地址都解析出 `__defaultVhost__`）。
    - 若 `vhost` 为其他域名（如 `live.example.com`）：`Host: <vhost>:<origin_port>`。
  - 若 `relay_token` 非空：追加 `"X-Relay-Token: " + relay_token + "\r\n"`。请求头顺序：`GET ... HTTP/1.1\r\nHost: ...\r\nX-Relay-Token: ...\r\nConnection: close\r\n\r\n`（先写固定头、再写 `X-Relay-Token`，上游短写分片逻辑 `request_sent` 已按字节偏移处理，无需改动）。

## 3. 401/403 拒绝状态机与观众失败传播

### 3.1 现状缺陷
1. `EdgeRelayManager::on_upstream_closed` 当前忽略 `http_status`，`kConnecting` 失败有需求就进 `kBackoff` 并无限重试。
2. `acquire_flv` 返回 `kOk` 后 `HttpFlvSession` 调用 `hub_->subscribe_async`：因为 `launch_pull` 先调了 `hub_->on_publish_start`，流在 Hub 里处于 `active` 但无 IDR 状态，所以观众成为 `WaiterState` 进入等待。
3. 上游失败进入 `Backoff` 时不会调用 `hub_->on_publish_stop`（注释写的是“Keep hub_active so waiting viewers in StreamHub stay queued up to wait_timeout”），观众一直等到 5 秒 `504`。如果我们在 401/403 时调 `on_publish_stop`：
   - 已发 `200` 的观众会收到 `0\r\n\r\n`（合理：上游被撤权断流）；
   - **未发 `200` 的冷流等待者会收到裸 `0\r\n\r\n`（畸形！）**——这就是 design 1 里发现必须先修的点。
   - 而且 `on_publish_stop` 后 `stream->active = false, ended = true`，如果随后需求还在而重新拉流成功，新一轮 `acquire_flv` / `tick` 里 `on_publish_start` 对 `stream->active == false` 的处理需要确认是否会重新激活并分配新 hub_generation（查看 `stream_hub.cpp:152` 起代码，确认 `on_publish_start` 在 `!active` 时会设置 `active=true, ended=false, generation=new_gen` 并唤醒/结束旧 waiters——实施前第一件事先读这段并写单测验证，若不满足则调整）。

### 3.2 状态机修改方案（固定冷却窗口防击穿）
- `AcquireStatus` 新增 `kUpstreamDenied`。
- `EdgeRelayConfig` 新增 `std::chrono::milliseconds deny_cooldown{3000};`（仅测试可注入更短时长；主程序默认 `3000 ms`，不额外加 CLI 参数以免膨胀配置面）。
- `RelayState` 保持五态不变（避免与现有 `Idle`/`Backoff` 分支冲突），在 `StreamEntry` 新增 `RelayTimePoint deny_until{};`（默认 `time_point{}` 表示无冷却）：
  - 收到 `on_upstream_closed(..., http_status)` 且 `(http_status == 401 || http_status == 403)` 时：
    - 归还 `active_pulls_` / `has_slot`，取出 `entry.handle` 放入 `PendingStop`，`entry.state = RelayState::kIdle`，`entry.retry_attempt = 0`，`entry.next_retry_at = {}`，`entry.hls_lease_until = {}`；
    - 置 `entry.deny_until = now + config_.deny_cooldown`；
    - 若 `entry.hub_active`，清 `hub_active = false` 并填 `stop_hub_generation`，在锁外 `execute_stop`（触发本地 `StreamHub`/`HlsManager` `on_publish_stop`，等待中的观众经修复后的 `on_end` 立即收到 `503` 并关闭）；
    - 打印 `EDGE_RELAY_STOP key=<key> gen=<g> reason=upstream_denied status=<401或403>`（不含凭据）。
  - `acquire_flv` / `touch_hls` 加锁检查：若 `entry.deny_until != RelayTimePoint{} && now < entry.deny_until`：
    - 直接返回 `AcquireStatus::kUpstreamDenied`（**不增加 `flv_viewers`、不续期 `hls_lease_until`、不更新 `deny_until`**），因此冷却期内无论多少新观众或轮询请求都不会触发 `start_pull`、不会击穿重试，也不会把冷却窗口无限顺延。
  - 冷却解除（在 `tick(now)` 开头与 `acquire_flv`/`touch_hls` 进入时判断）：若 `entry.state == RelayState::kIdle && now >= entry.deny_until`（且 `entry.deny_until != {}`），清 `entry.deny_until = {}`，当次新请求即可正常走一次 `kConnecting` 建连尝试；若失败仍 403 则再进入下一轮 3 秒冷却（限频为每 3 秒最多 1 次上游尝试，防止打源）。
  - 边界：冷却期内 `execute_stop` 取消了上游旧句柄，不会与新的建连混淆；所有回调仍严格校验 `relay_generation`。
- `EdgeRelayHooks` 不反向依赖 `cluster` 头文件：在 `http_session.hpp` 的 `flv` 命名空间定义 `enum class RelayAcquireResult { kOk, kLimited, kUpstreamDenied };`，把 `acquire_flv` 与 `touch_hls` 钩子类型改为 `std::function<RelayAcquireResult(const std::string&)>`，由 `main.cpp` 的 lambda 把 `cluster::AcquireStatus` 映射为 `RelayAcquireResult`（`kConcurrencyLimited`/`kShutdown` → `kLimited` 或 `kUpstreamDenied`；`kShutdown` 映射 `kUpstreamDenied` 或统一 `503` 均可，调用方都回 503，为清晰起见映射 `kShutdown` → `kLimited` 保持原行为，`kUpstreamDenied` → `kUpstreamDenied`）。
- `HttpFlvSession` 处理 FLV 拉流时 `acquire_flv` 返回：
  - `kOk` → 继续 `subscribe_async`；
  - `kLimited` → 维持原 `503 Service Unavailable`（`relay concurrency limit`）并关闭；
  - `kUpstreamDenied` / `kShutdown` → 返回 `503 Service Unavailable`（body `"upstream denied\n"`，不携带任何 token）并关闭，不注册到 `StreamHub`。
- `handle_hls_playlist` 处理 `touch_hls` 返回：
  - 非 `kOk`（`kLimited` / `kUpstreamDenied`）→ 返回 `503 Service Unavailable` 并关闭（因为不进入 `is_pulling` 分支，自然不会返回“playlist warming up”，也不会尝试订阅）。
  - 注意现有代码在 `playlist` 为空且 `!is_pulling(key)` 时返回 `404 playlist not ready`。对于已回源被拒的流，`touch_hls` 返回 `kUpstreamDenied` 时直接走统一 503 分支即可。

### 3.3 冷流等待者 `on_end` 修复（`http_session.cpp`）
- `HttpFlvSession` 已有 `std::atomic<bool> streaming_`，在 `on_ready`（`subscribe_async` 已就绪也会设置）时置 `true`。
- `on_end` lambda 投递到所属 Worker 的任务里执行时：
  - 若 `streaming->load()` 为 `true`（已发 HTTP 200 + FLV 头）：照旧 `writer.push_unit(0\r\n\r\n)` + `writer.close_after_flush()`。
  - 若 `streaming->load()` 为 `false`（还在冷流等待，HTTP 响应头一行都没发过）：`writer.push_unit(encode_raw_bytes_unit(build_http_simple_response(503, "Service Unavailable", "stream ended before ready\n"), false))` + `writer.close_after_flush()`。
  - 注意检查 `writer.close_after_flush()` 在队列仍有数据时的行为：`on_timeout` 已经在用完全相同的 `push_unit + close_after_flush` 模式发送 504，因此该模式已被证明有效。另在 `unsubscribe_if_needed` 里确认断开前会 unsubscribe，避免重入。

## 4. `http-flv-playback` 规格同步说明
冷流未就绪即被 `on_end` 关闭时的响应码原先规格未定义（只规定了超时 `504` 和断流后 `0\r\n\r\n`）。为严格一致，本变更的 delta 目录中额外放 `specs/http-flv-playback/spec.md`（MODIFIED `Requirement: 热流中途加入与非阻塞冷流限时等待` 或其下新增 Requirement + 新编号 `AC-13`：冷流未发头即收到流结束返回带状态行的 `503` 并关闭，已发头仍发 `0\r\n\r\n`），不改动原 `AC-06`–`AC-12` 编号与断言。同时在 `proposal.md` Impact 里列明 `http-flv-playback`。

## 5. 测试计划摘要
- 单元：
  - `access_control_tests`：`Purpose::kRelay` 登记/校验/撤销/过期/用途隔离/HTTP 控制接口 `purpose=relay` 与非法 purpose 400。
  - `flv_tests`：`X-Relay-Token` 头解析（分段、重复、空值、与 `?token=` 并存）、`relay`/`watch` 混用矩阵、HLS 带 `X-Relay-Token` 拒绝、撤销 `relay` 票据只断对应回源连接、冷流等待中 `on_end` 返回带 HTTP 状态行的 503 而热流收到 `0\r\n\r\n`。
  - `edge_relay_tests`：
    - `TcpHttpFlvUpstream` 真实连接本地 TCP 抓包桩，验证 `Host` 规则与 `X-Relay-Token` 头内容；模拟服务端返回 403 分段响应触发 `on_closed(gen, false, 403)`。
    - `EdgeRelayManager` + `FakeUpstreamTransport` 注入 `on_closed(gen, false, 403)`：验证立即回 `Idle`（`active_pull_count()==0`）、冷却窗口内 `acquire_flv`/`touch_hls` 返回 `kUpstreamDenied` 且不触发 `start_pull`、冷却不被新请求续期（在 `t0+1500ms` 高频调用 `tick`，`t0+2900ms` 仍无新建连，推进到 `t0+3001ms` 后恢复可发起一次建连）、恢复拉流成功；401 同行为；404/504/连接失败仍走退避重试。
- 进程黑盒（新增 `tests/auth_relay_process_test.py` 注册 CTest `auth_relay_process_lifecycle`，独立运行避免拉长旧套件）：
  - AC-09 新增 CLI 非法组合；
  - AC-10/11/12 单 Origin 黑盒 `X-Relay-Token` 与撤销/到期/日志脱敏；
  - AC-13 真实 Origin（鉴权）+ E1（无本地鉴权，带回源 token）+ E2（有本地鉴权，带回源 token）三进程推流拉流（HTTP-FLV + HLS）、并发合并建连数为 1、票据隔离与日志脱敏检查；
  - AC-15 真实双进程：Edge 配未登记的回源 token `BadR`（`deny_cooldown` 默认 3000 ms），在首次 403 后 1.5 秒内每 100 ms 以新连接请求一次，全部在 1 秒内收到合法 HTTP `503`（非裸 `0\r\n\r\n`、非 504），且 Origin 端只收到 **1** 次回源请求（以 Origin `EDGE_RELAY_START` 行数与 Origin 端观测计数双重核对）；Origin 首次补登记 `BadR` 为 `relay` 票据，待超过 3000 ms 冷却后新观众一次成功拉流。

## 6. 边界与风险
- **明文 HTTP 头风险**：`X-Relay-Token` 在链路上明文传输，适用于可信内网/VPC 或外部加密隧道；文档显式标注，不宣称防公网窃听。
- **回源票据有效期与续期运维**：票据过期或撤销后 Origin 会关闭回源连接并拒绝重连（403），Edge 进入 3 秒拒绝冷却窗口并按需重试（若票据未补则最多每 3 秒 1 次轻量 HTTP 请求，相比原先每 0.2–5 秒退避重试且各次均挂起 5 秒等待慢流，打源压力极低）。注意 `GrantStore` 现行规则：已撤销但未过期的票据不能同名重新登记复活（防旧凭据恢复）。因此控制面撤销回源票据后应**换发新 token 值并重启/更新 Edge `--origin-relay-token`**（或等待旧票据到期删除后同名再登记）；AC-15 的黑盒恢复验证采用“Origin 起初未登记 `BadR`，事后首次登记 `BadR`”的路径，完全契合现行 `GrantStore` 语义，不改动撤销保护规则。
