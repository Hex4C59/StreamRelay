# Proposal

**StreamRelay M1.2 · RTMP 推流接入**　Archived（2026-12-21 已验收并归档）。基于[已验收的 M1.1](../../../openspec/changes/archive/2026-12-21-add-network-lifecycle/tasks.md#验证记录)（`82506c8`）。

## Why

M1.1 已经验证了主从 Reactor、非阻塞连接、慢读隔离和 2 秒限时停机，但主程序仍停留在 `--echo` 本机 TCP 回显，无法接入真实推流端。M1.2 手写 RTMP 推流服务端协议栈与流键独占注册，为 M1.3（H.264/AAC 解析与 GOP 缓存）和 M1.4（HTTP-FLV 播放）提供可靠的原始音视频消息输入，并让 OBS 推流能直接连通 StreamRelay。

## What Changes

- **BREAKING**　按 M1.1 约定移除主程序 `--echo` 模式，改为显式启动 `--rtmp` 推流服务，默认监听 `127.0.0.1:1935`（支持 `--port 0` 自动分配，保留 `--workers`、`--idle-timeout-ms`、`--write-timeout-ms`），就绪行改为 `READY rtmp://127.0.0.1:<实际端口>`。底层网络库 `streamrelay_network` 抽离连接会话接口，M1.1 的网络层单元测试保留回显桩继续回归。
- 在 `src/protocol/rtmp/` 下完全手写 RTMP 推流协议栈（不依赖 FFmpeg、libav* 或第三方 RTMP 库）：
  - **简单握手**：处理 C0/C1/C2 与 S0/S1/S2（版本 `0x03`），支持任意分段到达，拒绝非法版本、截断或超限输入。
  - **Chunk 分拆与重组**：支持 1/2/3 字节 `csid`、fmt 0/1/2/3 消息头、扩展时间戳（`0xFFFFFF`）、多 `csid` 交错分块、动态 `Set Chunk Size` 与 `Abort` 消息。
  - **协议控制与 AMF0**：实现 `Window Acknowledgement Size`、`Set Peer Bandwidth`、`Set Chunk Size`、`Acknowledgement`、`User Control (PingRequest/PingResponse)` 以及 AMF0 最小子集（Number、Boolean、String、Object、Null、ECMA Array、Object End）的编解码与深度/长度保护。
  - **推流信令与媒体接收**：按序处理 `connect`、`releaseStream`、`FCPublish`、`createStream`、`publish`、`FCUnpublish`、`deleteStream`，并在发布建立后持续接收 `@setDataFrame`/`onMetaData`（type 18）、Audio（type 8）与 Video（type 9）原始消息。
- **规范化流键与单发布者互斥**：从 `tcUrl` 和 `publish` 名称解析并规范化 `(vhost, app, stream)`，剔除查询参数与协议后缀，拒绝空段、路径穿越和控制字符。同一流键同时只允许一个发布者，每次发布分配单调递增的 `stream_generation`；重复发布返回 `NetStream.Publish.BadName` 且不影响原流，断流后可重推，旧代次清理不能误伤新流。
- **非目标**：本次不做 H.264/AAC 内部解析、GOP 缓存、HTTP-FLV/HLS 播放、`play` 拉流命令、RTMPS 加密、复杂握手（HMAC-SHA256）、真实鉴权校验或 LiveMesh 联调。

**待集中确认的建议参数**　`--rtmp` 默认端口 `1935`（仅监听 `127.0.0.1`），服务端出站 `Set Chunk Size` 设为 `4096` 字节，允许对端入站 Chunk Size 范围为 `1` 至 `65536` 字节；单条控制/AMF0 消息上限 `64 KiB`，单条音视频消息上限 `2 MiB`，AMF0 最大嵌套深度 `16`；连接总数（256）与每连接输出队列上限（256 KiB）沿用 M1.1。

## Capabilities

### New Capabilities

- [`rtmp-ingest`](specs/rtmp-ingest/spec.md)　手写 RTMP 握手、Chunk/扩展时间戳、AMF0、推流信令、规范化流键、单发布者互斥与 OBS 推流接入，覆盖 AC-01 至 AC-14。

### Modified Capabilities

- [`server-lifecycle`](specs/server-lifecycle/spec.md)　移除 `--echo` 启动模式，迁移为 `--rtmp` 启动契约与 `READY rtmp://127.0.0.1:<实际端口>` 就绪行，覆盖 AC-15 至 AC-16；参数 Fail-Fast、启动失败释放与 2 秒限时停机语义保持不变。

## Impact

- 影响 `src/main.cpp`、`src/net/`（抽离会话回调接口）、新增 `src/protocol/rtmp/`、`CMakeLists.txt`、`tests/` 及 `README.md`。
- 不修改 `live-mesh` 仓库；独立验收不依赖 LiveMesh，OBS 仅用作本地互操作验证客户端。
