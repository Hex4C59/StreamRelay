# Design: add-edge-origin-relay (M3.1)

## 1. 模块边界与职责划分

严格遵守 `AGENTS.md` 目录与依赖约束：

- `src/protocol/flv/demuxer.hpp/.cpp`（归属 `streamrelay_flv`）：
  - `HttpFlvClientDemuxer`：无状态依赖的纯字节流状态机，负责解析上游 HTTP/1.1 响应头（状态行、头部大小上限 `8 KiB`、`Transfer-Encoding: chunked` 识别）、Chunked 解码（含 chunk-size 十六进制解析、chunk-ext 忽略、CRLF 校验、`0\r\n\r\n` 终止检测），以及 FLV 容器解封装（9 字节 `FLV\x01` 头 + 4 字节 `PreviousTagSize0` + 循环读取 11 字节 Tag Header + 载荷 + 4 字节 `PreviousTagSize`）。
  - 支持任意 1 字节分段和粘包；单个 FLV Tag 载荷上限 `2 MiB`（与 RTMP 入站一致）；不直接操作 socket，不依赖 `StreamHub` 或 `cluster`。
- `src/cluster/edge_relay.hpp/.cpp`（新建 `streamrelay_cluster` 静态库）：
  - `EdgeRelayManager`：管理单 Edge 进程内所有流键的回源状态机、并发合并、需求计数（FLV 观众数 + HLS 租约到期时间）、节点回源并发配额、退避抖动重试和代次隔离。
  - `UpstreamTransport` 抽象接口：`start_pull(stream_key, generation, callbacks)` 返回可取消的 `UpstreamHandle`（`cancel()`）；解耦回源状态机与底层网络传输，便于单元测试注入确定性故障与旧代次迟到回调。
- `src/cluster/http_flv_upstream.hpp/.cpp`（归属 `streamrelay_cluster`）：
  - `TcpHttpFlvUpstream`：实现 `UpstreamTransport`，使用独立轻量 `epoll` + `eventfd` 轮询线程管理所有非阻塞上游 TCP 连接（`SOCK_NONBLOCK | SOCK_CLOEXEC`），避免阻塞主/从 Reactor 工作线程。
  - 建连时将规范化流键 `<vhost>/<app>/<stream>` 映射为 HTTP 请求 `GET /<app>/<stream>.flv HTTP/1.1`（Host 携带 Origin 地址或规范化 vhost），接收数据流喂给 `flv::HttpFlvClientDemuxer`，解码后的 Video / Audio / Script Tag 携带 `relay_generation` 回调给 `EdgeRelayManager`。
- `src/net/server.hpp/.cpp` & `src/main.cpp`：
  - `Options` 新增 `bool enable_primary = true;`（Edge 模式为 `false`，跳过 RTMP 监听套接字创建，仅监听 `http_port` 并打印带 HTTP 回环地址与端口的唯一 `READY` 行）。
  - `main.cpp` 支持 `--role origin|edge`、`--origin <host:port>`、`--origin-grace-ms`、`--origin-max-concurrent`，同时完全兼容旧版 `--rtmp` 命令行参数。
- `src/protocol/flv/http_session.hpp/.cpp`：
  - 构造参数新增可选 `std::shared_ptr<cluster::EdgeRelayManager> relay = nullptr`。
  - HTTP-FLV 请求在进入 `hub_->subscribe_async(...)` 前先调用 `relay->acquire_flv(stream_key)`，并在 `on_close()` / 提前错误返回时精确配对 `relay->release_flv(stream_key)`（通过 `relay_acquired_` 原子标志保证至多释放一次）。
  - HLS `.m3u8` / `.ts` 请求调用 `relay->touch_hls(stream_key)` 续期租约并触发按需回源；若 `.m3u8` 尚未切片完成但回源正在进行中，返回 `503 Service Unavailable`（带 `Retry-After: 1`）提示播放器稍后重试而不阻塞工作线程。

## 2. 回源状态机与关键不变量

每路流键对应一个 `RelayStreamState`，所有状态迁移在 `EdgeRelayManager::mutex_` 下串行化，外部回调与传输调用全部在释放锁之后执行（避免锁重入与死锁）：

| 状态 | 含义 | 允许迁移 |
| --- | --- | --- |
| `Idle` | 无上游连接、无待重试任务 | 收到需求且并发配额允许 → `Connecting`（分配 `++next_generation_`）；并发满 → 拒绝或保持 `Idle` |
| `Connecting` | 已占位并发配额，正在异步建连/等待首包 | 收到 HTTP 200 且首个有效 FLV 头/Tag → `Live`；建连/HTTP 错误 → `Backoff`（若仍有需求）或 `Idle`（若需求为 0）；需求归零 → 取消在途句柄 → `Idle` |
| `Live` | 上游流正常拉取并注入本地 `StreamHub` + `HlsManager` | 需求归零 → `Grace`（记录 `grace_deadline = now + grace_ms`）；上游断流/错误 → 通知 `on_publish_stop`，有需求则进 `Backoff`，无需求进 `Idle` |
| `Grace` | 上游保持活跃，等待无人观看宽限期到期 | 宽限期内新需求到达 → 立即回到 `Live`（复用原连接与原 `generation`）；宽限期满且 `generation` 未变且需求仍为 0 → 关闭上游、`on_publish_stop` → `Idle`；上游意外断流 → `Idle` |
| `Backoff` | 上游失败后等待单计时器退避重试 | 退避到期且仍有需求且配额允许 → `Connecting`（新 `generation`）；需求归零 → 取消退避 → `Idle` |

### 关键不变量

1. **单次建连合并（Singleflight）**：登记 `Connecting` 状态和 `generation` 在释放锁调用 `transport->start_pull(...)` 之前完成，并发进入的其他订阅者立即观察到 `Connecting` 并直接复用。
2. **代次隔离（Generation Fencing）**：`on_upstream_connected(key, gen)`、`on_upstream_tag(key, gen, ...)`、`on_upstream_closed(key, gen, reason)` 入口首先比对 `state->generation == gen`，不匹配立即丢弃，绝不触发 `StreamHub`/`HlsManager` 写入、状态变更或并发槽位重复释放。
3. **退避与抖动**：`delay = min(base_backoff_ms * (1 << min(attempt, 10)), max_backoff_ms) + jitter`，其中 `jitter` 取自可控确定性伪随机源 `[0, jitter_ms]`；每路流最多存在一个 `next_retry_at`，由周期性 `tick(now)` 驱动，绝不产生并发重复重试。
4. **HLS 请求间隙保护**：`touch_hls(key)` 将 `hls_lease_until = max(hls_lease_until, now + hls_lease_ms)`（默认 `hls_lease_ms = 10000 ms`，覆盖默认 2s 切片的多次轮询间隙）。有效需求判定为 `flv_viewers > 0 || now < hls_lease_until`。
5. **优雅停机**：`EdgeRelayManager::shutdown()` 取消所有在途上游连接、停止后台 `epoll` 线程并释放并发配额，确保进程退出无泄漏、无悬空回调。

## 3. 默认参数

| 参数 | 默认值 | 说明 |
| --- | --- | --- |
| `--role` | `origin` | 可选 `origin` / `edge`（显式 `--rtmp` 等价于 `--role origin`） |
| `--origin` | 无（Edge 必填） | `<host:port>`，支持 IPv4 / 主机名与 1..65535 端口 |
| `--origin-grace-ms` | `5000` | 无人观看宽限期（毫秒，范围 `50..300000`） |
| `--origin-max-concurrent` | `64` | 节点级最大并发回源路数（范围 `1..1024`） |
| `hls_lease_ms` | `10000` | 单次 HLS `.m3u8`/`.ts` 访问续期的需求租约时长 |
| `base_backoff_ms` / `max_backoff_ms` / `jitter_ms` | `200` / `5000` / `100` | 失败退避基数、上限与抖动范围 |
