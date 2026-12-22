# Proposal

**StreamRelay M1.4 · HTTP-FLV 播放与慢读隔离**　Archived（已验收并归档，基于[已归档的 M1.3](../../../openspec/changes/archive/2026-12-21-add-media-gop-cache/tasks.md#验证记录) `a9df91b`）。

## Why

M1.1 至 M1.3 已经打通了主从 Reactor 网络层、RTMP 推流接入、H.264/AAC 解帧、有界 GOP 缓存与 `StreamHub` 中途订阅，但服务端仍缺少对外播放出口，VLC 和 flv.js 还无法实际拉流观看画面。M1.4 在 `src/protocol/flv/` 手写 HTTP/1.1 Chunked 与 FLV 封装器，配合跨 Reactor 有界投递与非阻塞冷流等待，在不阻塞事件线程、不让慢观众影响发布者或正常观众的前提下发布 HTTP-FLV 直播出口，为 M1.5 真实单路端到端验收做好准备。

## What Changes

- **HTTP-FLV 封装器（`src/protocol/flv/`）**：
  - **FLV Header**：9 字节标准头部（`FLV\x01` + 音视频标志位 `0x05` + DataOffset `9`）及首个 4 字节 `PreviousTagSize0`（`0`）。
  - **FLV Tag 与 PreviousTagSize**：按大端序手写 11 字节 Tag Header（TagType `18`/`9`/`8`、24 位 DataSize、24 位低位时间戳 + 8 位高扩展时间戳、24 位 StreamID `0`）、负载字节（直接复用 `MediaPacket::payload`）及 4 字节 `PreviousTagSize = 11 + DataSize`。
  - **HTTP/1.1 Chunked 传输封装**：响应头 `HTTP/1.1 200 OK`、`Content-Type: video/x-flv`、`Transfer-Encoding: chunked`、`Cache-Control: no-cache`、`Access-Control-Allow-Origin: *`（便于 flv.js 浏览器拉流验证）、`Connection: close`；每个完整 FLV 单元（Header 或单个完整 Tag + PreviousTagSize）编码为一个独立的 `<hex-size>\r\n<data>\r\n` Chunk，短写时严格从原偏移续写，不跳过或截断已开始发送的块。
- **HTTP 请求解析与流键映射**：
  - 在 `src/protocol/flv/http_session.*` 手写最小 HTTP/1.1 请求解析器（仅接受 `GET` 和 `OPTIONS` CORS 预检，解析 `Host` 与请求路径，容忍逐字节分段与粘包，拒绝超长请求头、非 GET/OPTIONS 方法或畸形路径）。
  - 复用 `streamrelay::rtmp::normalize_stream_key` 将 `Host` + `/<app>/<stream>.flv?query` 映射到与 RTMP 推流完全一致的规范化流键，排除 `.flv` 后缀和临时查询参数。
  - 错误响应语义：非法请求返回 `400 Bad Request`；未知流键返回 `404 Not Found`；冷流等待超时返回 `504 Gateway Timeout`；流正常结束时发送 HTTP Chunked 终止块 `0\r\n\r\n` 并关闭连接。
- **非阻塞冷流等待与跨线程安全投递**：
  - 在 `src/media/stream_hub.*` 新增非阻塞异步订阅接口 `subscribe_async` 与超时清理方法（**禁止**在 Reactor 事件线程阻塞调用 `condition_variable::wait_until`）。
  - 在 `src/net/` 为 `Worker` / `Inbox` 增加带 `ConnectionId`（槽位 + 代次）校验的跨线程定向投递接口 `post_data`（以及主动关闭 `request_close`）：当 `StreamHub` 在发布者线程产生新包时，仅向观众所属 `Worker` 投递数据并经 `eventfd` 唤醒，由观众所属 `Worker` 串行写入其发送队列；遇连接已关闭、槽位复用或队列超过硬上限时安全丢弃/断开该慢连接，绝不阻塞发布者或其他正常观众。
- **多监听与启动契约**：
  - 在 `src/main.cpp` 与 `src/net/server.*` 支持可选的 HTTP-FLV 监听端口 `--http-port`（默认 `8080`，`0` 自动分配，仅绑定回环地址 `127.0.0.1`），与 RTMP 监听（`--port`，默认 `1935`）共用同一组 `Worker` 线程池与 2 秒限时停机逻辑。
  - **对接资料**：在 `README.md` 补充实测启动配置、RTMP 推流与 HTTP-FLV 播放地址对应样例、支持编码以及 `404`/`504`/重复发布/断流时对端实际看到的结果。
- **非目标**：本次不做 VLC/flv.js 实机播放与首帧 P95 ≤ 500 ms 统计（M1.5）、有界内存池与按 GOP 跳帧慢读恢复（M2.1，M1.4 直接采用队列硬上限和写超时断开）、HLS/TS 切片（M2.2）、HTTP 鉴权、Range 请求、HTTPS 或 LiveMesh 联调。

**待集中确认的建议参数**
- `--http-port` 默认值：`8080`（范围 `0..65535`，`0` 自动分配），仅绑定 `127.0.0.1`；启动就绪行格式为 `READY` 后跟 RTMP 与 HTTP 两个回环监听地址。
- HTTP 请求头上限：`8 KiB`（超出返回 `400 Bad Request` 并关闭连接）。
- 播放器发送队列硬上限与写超时：建议对 HTTP-FLV 连接单独设为 `2 MiB`（避免 6000 Kbps OBS 视频的大 IDR 快照瞬间触发 `256 KiB` 误断），同时保留 `--write-timeout-ms` 默认 `5000 ms` 兜底；网络层底层回归单测仍维持 `256 KiB` 上限验证。
- 找不到流 vs 冷流等待策略：该流键当前无活跃发布者时立即返回 `404 Not Found`；已存在活跃发布者但尚未收到首个可解码起点（配置 + IDR）时，非阻塞等待最长 `5000 ms`，超时返回 `504 Gateway Timeout`。

## Capabilities

### New Capabilities

- [`http-flv-playback`](specs/http-flv-playback/spec.md)　HTTP/1.1 请求解析、FLV Header/Tag/PreviousTagSize 封装、Chunked 短写续传、热流中途加入、非阻塞冷流等待、慢观众硬上限与写超时隔离，覆盖 AC-01 至 AC-12。

### Modified Capabilities

- [`server-lifecycle`](specs/server-lifecycle/spec.md)　新增 `--http-port` 参数（默认 `8080`），就绪行更新为同时包含 RTMP 与 HTTP-FLV 实际监听地址。

## Impact

- 新增 `src/protocol/flv/`（`muxer.hpp/.cpp`、`http_session.hpp/.cpp`）及 `tests/flv_test.cpp`。
- 扩展 `src/net/`（双监听支持、`Worker` 跨线程定向投递与代次安全）、`src/media/stream_hub.*`（非阻塞异步订阅 `subscribe_async` 与等待超时清理）、`src/main.cpp`、`CMakeLists.txt`、`tests/process_test.py` 与 `README.md`。
- 不修改 `live-mesh` 仓库；M1.1、M1.2 与 M1.3 既有测试全部保持回归。
