# Proposal: add-edge-origin-relay (M3.1)

## Why

M1 与 M2 已完成单机 RTMP 推流接入、H.264/AAC 解帧与 GOP 缓存、有界内存池零拷贝扇出、慢读恢复，以及手写 188 字节 MPEG-TS 内存切片与 HLS 播放。单节点已具备完整的直播分发能力，但跨地域扩展和高并发场景需要 **Origin（源站）+ Edge（边缘节点）** 分层架构：主播只需向 Origin 推一份流，Edge 节点按观众需求向 Origin 拉取一份上游流并在本地复用分发给多路 HTTP-FLV 与 HLS 观众。

本变更聚焦 **M3.1（回源归属与故障恢复）**，在严格遵循单进程角色隔离与无外部媒体库约束的前提下，先打通并验证按需回源状态机、并发请求合并（Singleflight）、退避抖动、无人观看宽限期重入、HLS 请求间隙续期及旧代次回调隔离，为 M3.2 千级并发压测打下可靠基础。

## What Changes

1. **手写 HTTP-FLV 客户端解封装（`src/protocol/flv/demuxer.hpp/.cpp`）**
   - 实现增量式 HTTP/1.1 响应头解析（状态码、Transfer-Encoding: chunked / 非 chunked 校验）与 Chunked 帧解码，支持任意 TCP 分段与粘包。
   - 实现增量式 FLV 流解封装（9 字节 FLV Header + `PreviousTagSize0` + 11 字节 Tag Header + 扩展 32 位时间戳 + Payload + 4 字节 `PreviousTagSize`），将 Video / Audio / Script Tag 回调给上层；遇到非法签名、超限 Tag 或畸形分块立即报错拒绝。
2. **边缘回源状态机与请求合并（`src/cluster/edge_relay.hpp/.cpp`、`src/cluster/http_flv_upstream.hpp/.cpp`）**
   - 引入每流状态机：`Idle → Connecting → Live → Grace / Backoff → Idle`，每次上游建连分配单调递增的 `relay_generation`。
   - 实现单 Edge 进程内按规范化流键合并并发首次订阅：先登记 `Connecting` 与 `relay_generation`，再触发唯一一次上游建连；`Connecting`、`Live`、`Grace`、`Backoff` 期间的新订阅均复用同一状态。
   - 区分 HTTP-FLV 连接计数需求与 HLS 租约续期需求（`.m3u8` 与 `.ts` 访问自动续期，避免拉片间隙误触发断连）。
   - 支持无人观看宽限期（默认 `5000 ms`）：宽限期内新观众重入立即取消计时器并复用原上游连接；宽限到期且仍无需求、代次未变时关闭上游并释放本地流。
   - 支持节点级最大回源并发限制（默认 `64`）、上游失败后的单计时器指数退避 + 抖动重试（无并发重复重试）、需求归零时取消在途建连/待重试任务，以及所有回调的严格代次校验（旧代次回调不得污染或关闭已重建的流）。
   - 提供可注入的 `UpstreamTransport` 抽象接口：生产环境使用基于非阻塞 Linux socket + `epoll`/`eventfd` 的 `TcpHttpFlvUpstream` 向 Origin 拉取 HTTP-FLV；单元测试使用确定性内存桩实现毫秒级全场景覆盖。
3. **Origin / Edge 启动模式与统一装配（`src/net/server.hpp/.cpp`、`src/protocol/flv/http_session.hpp/.cpp`、`src/main.cpp`）**
   - 保留 `--rtmp` 兼容模式（等价于 `--role origin`）；新增 `--role origin|edge`、`--origin <host:port>`、`--origin-grace-ms`、`--origin-max-concurrent`。
   - Edge 模式仅监听 `--http-port`（不监听 RTMP 推流端口），标准输出打印带 HTTP 回环地址与实际端口的唯一 `READY` 行；Origin 地址缺失或非法、角色与参数冲突时 Fail-Fast 输出 `START_FAILED` 并以非零码退出。
   - Edge 侧 HTTP 播放会话在收到 HTTP-FLV 或 HLS 请求时触发 `EdgeRelayManager` 按需拉流并复用本地 `StreamHub` 与 `HlsManager`，实现一拉多放（同一路回源同时服务本地多路 HTTP-FLV 与 HLS 观众）。
4. **单元测试与双进程黑盒集成测试（`tests/edge_relay_test.cpp`、`tests/process_test.py`）**
   - 覆盖 FLV 客户端解封装字节样本测试、并发首次订阅单次建连、源站故障单计时器退避抖动、宽限期重入与到期归零、HLS 租约续期、回源并发上限及旧代次回调注入隔离。
   - 新增真实 Origin + Edge 双进程端到端黑盒测试：推流到 Origin，多路观众连 Edge 并发拉取 HTTP-FLV 与 HLS，验证单次上游回源、宽限期重入与无人观看后上游连接归零。

## Non-Goals

- M3.2 千级并发压测工具（`tools/`）与调优报告（留待 M3.2 单独实施）。
- RTMP 协议回源、多源站主备切换、HTTPS/TLS 回源与鉴权签名透传。
- LiveMesh 控制面联动或分布式集群调度。

## Impact

- 新增模块：`src/protocol/flv/demuxer.{hpp,cpp}`、`src/cluster/edge_relay.{hpp,cpp}`、`src/cluster/http_flv_upstream.{hpp,cpp}`、`tests/edge_relay_test.cpp`。
- 改动模块：`CMakeLists.txt`、`src/net/server.{hpp,cpp}`、`src/protocol/flv/http_session.{hpp,cpp}`、`src/main.cpp`、`tests/process_test.py`、`README.md`。
- 严格保持既有 Origin 模式（`--rtmp`）及 M1/M2 全部 60 项测试与 8 项进程测试行为向后兼容。
