# Tasks

**状态**　Accepted（开发者于 2026-12-25 确认提案范围、编号场景、关键设计与验证计划，并于 2026-12-25 验收并授权同步正式规格与归档；归档位置 `openspec/changes/archive/2026-12-25-add-authenticated-origin-relay/`。验收不授予 Git 提交、推送或部署权限，本地改动仍保留未提交）。

每项行为按红灯（失败测试与原因确认）→ 最小实现 → 重构回归推进。环境：WSL2 `Ubuntu-24.04`，GCC 13.3 / Clang 18.1，非回环网卡 IPv4 `172.20.106.76`（`eth0`）。

## 1. `relay` 票据用途与控制接口

- [x] 1.1 AC-07、AC-10、AC-12（GrantStore 层）在 `tests/access_control_test.cpp` 新增 `AccessControlTest.AC07AC10AC12RelayPurposeIsolationAndLifecycle`。
  - **红灯记录**（`cmake --build --preset debug --target access_control_tests --parallel 4 && ctest --preset debug -R AC07AC10AC12RelayPurposeIsolationAndLifecycle --output-on-failure`）：测试先用 `static_cast<Purpose>(2)` 规避编译失败，运行后 `purpose=relay` 的控制请求返回 `400`，`grants2->size()` 为 `0`（预期 1）。原因与 AC-07 对应：控制接口不认识 `relay` 用途。
- [x] 1.2 最小实现 `src/access/control.hpp`（`Purpose::kRelay = 2`）与 `src/access/control.cpp`（`purpose` 参数解析增加 `relay` 分支，`GrantStore` 原有锁内校验/撤销/到期逻辑直接复用）。
  - **绿灯证据**：`access_control_tests` 全量 12/12 通过（含新用例用途隔离、同票据换用途拒绝、撤销只断 `relay` 连接不影响 `watch`、短 TTL 到期关闭）。

## 2. Origin 侧 `X-Relay-Token` 校验与冷流结束协议修复

- [x] 2.1 AC-10、AC-11、AC-12 在 `tests/flv_test.cpp` 新增 `FlvHttpSession.AC10AC11AC12RelayHeaderAndPurposeIsolation`（12 组请求矩阵 + 撤销隔离断言）与 `CapturedSession`（带真实 `post_task` 投递与 `ConnectionWriter` 字节捕获的测试上下文）。
  - **红灯记录**：`ctest --preset debug -R "AC10AC11AC12RelayHeaderAndPurposeIsolation|AC13HttpFlvColdWaitEndReturns503"` → 2 项全失败：`X-Relay-Token: relay-R` 拉 FLV 返回 403 而非 200（`HttpRequest` 尚不支持该头）；`?token=` 与 `X-Relay-Token` 组合未被特殊处理。
- [x] 2.2 最小修改 `src/protocol/flv/http_session.hpp/.cpp`：`HttpRequest` 新增 `relay_token` / `has_relay_token`；`HttpRequestParser` 拒绝重复 `X-Relay-Token`、超长（>256）或含空白控制字符的值；`HttpFlvSession::authorize` 区分 FLV（允许 `X-Relay-Token`）与 HLS（不豁免 `relay`），并存双凭据返回 400，未开鉴权时忽略凭据头/参数（补测 `FlvHttpSession.AC08UnauthenticatedModeIgnoresRelayHeaderAndQueryTokens` 通过）。连接登记字段统一改名为 `bound_token_` 以便 `on_close` 对 `relay`/`watch` 一并 `detach`。
  - **绿灯证据**：`ctest --preset debug -R "Flv|Hls|Pool|SlowReader|AccessControl|AccessEndpoint"` → **41/41 通过**。
- [x] 2.3 AC-13（http-flv-playback 增量）在 `tests/flv_test.cpp` 新增 `FlvHttpSession.AC13HttpFlvColdWaitEndReturns503AndHotEndReturnsTerminator`。
  - **红灯记录**：冷流未就绪收到 `on_publish_stop` 后，sink 输出为裸 `"0\r\n\r\n"`（输出打印 `0`），找不到 `"HTTP/1.1 503 Service Unavailable"`，与 AC-13 红灯完全吻合。
  - **绿灯实现**：`HttpFlvSession` 的 `on_end` 捕获 `streaming_` 原子标志：已发 `200 OK`（`streaming_ == true`）照旧发 `http_chunk_terminator()`；未发头则发送 `build_http_simple_response(503, ...)`，两者均 `close_after_flush()`。复跑测试通过。

## 3. Edge 回源凭据参数、Host 规则与 401/403 冷却状态机

- [x] 3.1 AC-14、AC-09（上游请求构造与分段响应）在 `tests/edge_relay_test.cpp` 新增 `EdgeRelayTest.AC14_UpstreamRequestHostAndRelayTokenWireFormat`（真实本地 TCP 监听抓包桩，覆盖回环、非回环 IP、自定义域名 vhost、有/无 token、上游分段 403 解析）。
  - **红灯记录**：首次跑出请求字节缺 `X-Relay-Token:` 头，`Host` 写成 `origin.host`（如 `localhost` 而非 `127.0.0.1`），与 AC-14 断言不符。（测试调试期间曾因第 3 组误用不存在的外网域名 `upstream.example.com` 走 DNS 导致 `accept` 阻塞，属测试桩数据错误，改为本机 `eth0` 非回环 IPv4 加 `poll(3s)` 超时保护后恢复正常红灯断言。）
- [x] 3.2 最小实现 `src/cluster/http_flv_upstream.hpp/.cpp`：`TcpHttpFlvUpstream` 构造函数接收可选 `relay_token`；按 `stream_key` 首段 `vhost` 生成 `Host`（默认 `__defaultVhost__` 固定写 `127.0.0.1:<port>`，非默认 vhost 写 `<vhost>:<port>`）；`relay_token` 非空时追加唯一 `X-Relay-Token: <token>\r\n`；URL 路径保持 `/<app>/<stream>.flv` 无 `?token=`。复跑 AC14 转绿。
- [x] 3.3 AC-15、AC-16（状态机部分）在 `tests/edge_relay_test.cpp` 新增 `EdgeRelayTest.AC15AC16UpstreamDeniedCooldownAndNonAuthBackoff`。
  - **红灯记录**：401/403 关闭后原实现进入 `kBackoff`（状态断言 `kIdle` 失败），且冷却期 `acquire_flv` 预期 `kUpstreamDenied`（测试用 `static_cast<AcquireStatus>(3)`）实际返回 `kOk`。
  - **自审补充红灯**：新增“同代次重复迟到 `on_closed(403)` 在已 `Idle` 时不得顺延 `deny_until`”断言，原实现重进 401/403 分支导致 3011 ms 时仍处冷却（`pull_count` 未增加而失败）。最小修复：`on_upstream_closed` 在 `prev_state == RelayState::kIdle` 时幂等直接返回。
- [x] 3.4 最小实现 `src/cluster/edge_relay.hpp/.cpp`（`AcquireStatus::kUpstreamDenied = 3`、`EdgeRelayConfig::deny_cooldown = 3000ms`、`StreamEntry::deny_until`、401/403 冷却分支、冷却内 `acquire_flv`/`touch_hls` 直接拒绝且不续期、`kIdle` 幂等忽略迟到关闭、`EDGE_RELAY_DENIED` 无凭据日志）与 `http_session.hpp/.cpp`（`RelayAcquireResult` 枚举与 `acquire_flv`/`touch_hls` 钩子返回类型，非 `kOk` 返回 503）与 `src/main.cpp`（`--origin-relay-token` / `STREAMRELAY_ORIGIN_RELAY_TOKEN` 解析、CLI/环境变量冲突检测、Origin 模式禁止携带、凭据不写入日志、`TcpHttpFlvUpstream` 注入 token、`map_acquire` 映射）。顺带将 HLS 分片 `touch_hls` 返回值纳入检查（原代码忽略返回值，非 `kOk` 现返回 503）。
  - **绿灯证据**：`edge_relay_tests` 与全量单元测试全部通过。

## 4. 端到端多进程黑盒验证

- [x] 4.1 / 4.2 编写 `tests/auth_relay_process_test.py` 并注册 CMake 测试 `auth_relay_process_lifecycle`（`TIMEOUT 90`），4 个黑盒用例全部通过（Debug 下 4.77 s）：
  - `test_ac09_cli_fail_fast_and_secret_hygiene`：空 token、CLI 与环境变量冲突、Origin 携带 `--origin-relay-token` / 环境变量均 `START_FAILED` 非零退出且错误输出不含 token 原文；Edge 仅传环境变量正常 `READY`、优雅退出 0 且不泄露 token。
  - `test_ac13_three_process_authenticated_relay_and_revoke_isolation`：真实 Origin（鉴权）+ E1（本地无观众鉴权 + 回源票据 `r1`）+ E2（本地开观众鉴权 + 回源票据 `r2`）三进程端到端：
    - Origin 直接拒绝无凭据、`X-Relay-Token` 放 `watch` 票据、HLS 携带 `X-Relay-Token`（403）；
    - E1 无 `?token=` 拉 HTTP-FLV 与 HLS（`.m3u8` + `.ts` 且 TS 首字节 `0x47`）成功；E2 无票据或持 Origin 的 `watch` 票据返回 403，持 E2 本地 `watch` 票据拉 FLV 与 HLS（分片 URL 带 `?token=` 可下载）成功；
    - E1/E2 各并发 3 个 FLV 观众时，Origin 端 `subscribers` 稳定为 **3**（E1 回源 1 条 + E2 回源 1 条 + 直连 Origin 观众 1 条），证明每 Edge 每流回源严格单连接合并；
    - 纯 FLV 独立流验证观众全走后宽限期到期 `reason=grace_expired` 自动释放上游连接，`subscribers` 归零（HLS 租约默认 10 秒，测试区分了 HLS 租约持有与纯 FLV 宽限释放两种机制）；
    - 撤销 E1 的 `r1` 后，E1 活动观看连接被关闭、后续重连被拒，而 E2（`r2`）和直连 Origin 的观众不受影响；所有进程输出均不含任何票据/控制密钥原文。
  - `test_ac13_combined_non_loopback_bind_and_authenticated_relay`：Origin 绑非回环网卡 IP `172.20.106.76` 开鉴权、Edge 绑 `172.20.106.76` 并以 `--origin 172.20.106.76:<port>` + `--origin-relay-token` 回源，观众通过非回环 IP 拉流 200 成功且日志无凭据。
  - `test_ac15_denied_cooldown_no_retry_storm_and_recovery_after_registration`：Origin 起初未登记 `BadR`：首波 3 个并发 FLV 观众 + 随后 1.5 秒每 100 ms 新请求（交替 FLV 与 M3U8）全部在 `<2s`（实际毫秒级）收到完整 `HTTP/1.1 503` 而非裸 `0\r\n\r\n`；观察窗内 Edge 的 `EDGE_RELAY_START` 行数严格为 **1**；随后在 Origin 首次补登记 `BadR` 为 `relay` 票据并推流，待 3 秒冷却结束后新观众一次拉到 `200 OK` + FLV 数据。
  - 调试记录（测试侧修正，非削弱断言）：初版 HLS 测试在 Edge 建回源前一次性推完所有 IDR，Edge 回源注入器错过已推帧导致一直等不到新切片窗口，改为回源触发后持续按时间戳递增推 IDR（与既有 M3.1 HLS 进程测试同一节奏）；`pureflv` 测试误复用绑定其他流键的发布票据被 `GrantStore` 400 拒绝，改为独立票据；并为 `ProcessHandle` 显式关闭管道句柄消除 `ResourceWarning`。

## 5. 全量回归、文档与交付

- [x] 5.1 WSL2 Linux 四套 CMake 预设全量 CTest（日志：`test-results/m3-post-20261225/combined-all-presets.log` 与 `final-ctest-summary.log`）：
  - `debug`（g++）：**94/94 通过**（最终复测一次通过；中途单独一次运行 release 时曾遇到变更一已记录的 `AccessEndpointTest.AC07HeaderAndBodySizeBoundaries` 既有控制接口 RST 偶发问题，本次四套全量复测该用例四套全部通过）。
  - `release`（g++）：**94/94 通过**。
  - `asan-ubsan`（clang++）：**94/94 通过**，无 ASan/UBSan 报错（插桩目标覆盖 `streamrelay_access`、`streamrelay_flv`、`streamrelay_cluster`、`streamrelay_network` 等改动库）。
  - `tsan`（clang++）：**94/94 通过**，无 TSan 竞态报错。
  - C++ 编译告警：`warning:`（`.cpp` 编译）计数为 **0**。
  - `build/server`（`-DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release`）独立构建 + 进程测试：`process_test.py` **9/9 OK**（4.451 s）、`access_process_test.py` **7/7 OK**（9.666 s）、`listen_address_test.py` **5/5 OK**（0.713 s）、`auth_relay_process_test.py` **4/4 OK**（4.755 s）。
- [x] 5.2 更新 `README.md`（三种 `purpose` 用途矩阵、`--origin-relay-token` / 环境变量、`X-Relay-Token` 与歧义/Host 规则、401/403 冷却与 503 语义、Edge 本地鉴权与回源凭据组合、curl 配置示例、明文头与续期边界、错误行为表、新 CTest 名称）、`ARCHITECTURE.md`（回源票据与 `Host`/冷却规则）、`src/access/AGENTS.md`（`relay` 用途隔离约束）与 `ROADMAP.md`（变更进度）。
- [x] 5.3 `openspec validate add-authenticated-origin-relay --strict` 与 `openspec validate add-configurable-listen-address --strict` 均通过。

## 未验证项与边界

- **未实现能力（Non-Goals）**：TLS 加密回源（`X-Relay-Token` 明文 HTTP 头）、Edge 自动向 Origin 控制接口注册/续期票据、RTMP 协议回源、票据跨 Origin 重启持久化。
- **未测试环境**：跨物理机网络与公网部署（仅在单机回环与单机非回环网卡 IP `172.20.106.76` 验证）；LiveMesh 控制面全流程联调重跑（本变更不修改 LiveMesh 接口，LiveMesh 适配器只用 `publish`/`watch` 票据，与 `relay` 互不干扰）。
- **既有偶发风险（不在本次范围）**：`ControlServer` 对超限头部请求未读完即关闭 socket 触发 TCP RST，导致 `AccessEndpointTest.AC07HeaderAndBodySizeBoundaries` 偶发收不到 400（40 次约复现 1 次），已在变更一 `tasks.md` 记录根因。
- **未执行操作**：Git 提交、推送、合并、部署，以及同步 `openspec/specs/` 正式规格和归档（均待开发者明确验收与授权）。

## 开发者验收（2026-12-25）

- **验收结论**：Accepted。开发者确认验收 `add-authenticated-origin-relay`，包括 `purpose=relay` 票据用途隔离、Origin 侧 `X-Relay-Token` 校验与撤销/到期断连、Edge `--origin-relay-token` / `STREAMRELAY_ORIGIN_RELAY_TOKEN` 与回源 `Host` 规则、上游 401/403 固定 3 秒冷却防打源与恢复、冷流未就绪结束返回完整 HTTP 503 修复，以及四套 Linux 预设 94/94 与独立 Release 进程测试（`process_test.py` 9/9、`access_process_test.py` 7/7、`listen_address_test.py` 5/5、`auth_relay_process_test.py` 4/4）。
- **验收范围边界**：未包含 TLS 加密回源、自动票据续期、跨物理机网络实测与 LiveMesh 全流程联调重跑；既有 `ControlServer` 超限头关闭 RST 偶发问题未修改。
- **归档**：经开发者授权，同步 `media-access-control`、`edge-origin-relay`、`http-flv-playback` 正式规格并将变更移入 `openspec/changes/archive/2026-12-25-add-authenticated-origin-relay/`；本次验收不授予 Git 提交、推送或部署权限。
