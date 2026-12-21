# Design

## Context

[StreamRelay M1.1](../../../openspec/changes/archive/2026-12-21-add-network-lifecycle/tasks.md#验证记录)（`82506c8`）已交付主从 Reactor、非阻塞 socket、有界收发 Buffer、空闲/写阻塞超时、跨线程有界队列和 2 秒限时停机。当前 `Worker::service` 把读到的字节直接回写到同一连接的输出缓冲，主程序仅接受 `--echo`。

按 `AGENTS.md` 目录职责约束：`src/net/` 不得理解流键、编码或协议命令，`src/protocol/rtmp/` 负责握手、分块、命令和媒体接入且不管理观众列表或 GOP。

## Goals / Non-Goals

- **Goals**
  - 在 `src/net/` 抽离极简连接会话回调接口，使网络层只管字节收发、超时与关闭，协议状态留在 `src/protocol/rtmp/`。
  - 在 `src/protocol/rtmp/` 实现零外部媒体库依赖的 RTMP 推流服务端：简单握手、Chunk 编解码（含 1/2/3 字节 `csid` 与扩展时间戳）、协议控制消息、AMF0 最小子集、推流信令状态机与流键规范化。
  - 提供线程安全、代次隔离的单发布者注册表，确保同键冲突拒绝、断流重推与旧代次清理安全。
  - 将主程序切换为 `--rtmp` 模式，完整保留 M1.1 的 Fail-Fast、2 秒限时停机与网络底层单测。
- **Non-Goals**
  - 不解析 H.264 SPS/PPS/NALU 或 AAC AudioSpecificConfig，不建 GOP 缓存（留给 M1.3）。
  - 不实现 HTTP-FLV/HLS 出口或 RTMP `play` 拉流（留给 M1.4/M2.2）。
  - 不实现复杂加密握手（HMAC-SHA256）、RTMPS、公网监听、真实鉴权或 LiveMesh 适配器。

## Decisions

### 1. 网络层与协议层解耦方式

- **方案**：在 `src/net/` 中定义轻量级 `Session` 接口（或工厂回调 `SessionFactory`）：
  - `on_data(std::string_view chunk, ConnectionSink& sink) -> SessionAction`（`kContinue` / `kClose`）
  - `on_close()`（连接关闭时恰好触发一次，由所属工作线程串行调用）
  - `ConnectionSink` 仅暴露 `send(std::string_view bytes) -> bool`（超输出队列上限返回 `false`）与 `close()`，不暴露底层 `fd` 或 `epoll`。
- **替代方案**：让 `Worker` 直接依赖 `RtmpSession`。拒绝该方案，因为这会违反 `AGENTS.md` 中 `src/net/` 不得耦合协议层的边界，也会破坏 M1.1 纯网络层单测的独立性。
- **代价**：每条连接多一个 `std::unique_ptr<Session>`，连接创建与关闭各一次虚调用，开销可忽略。

### 2. RTMP 模块内部划分（`src/protocol/rtmp/`）

保持平坦、自包含的组件划分，避免过度抽象：
- `amf0.hpp / amf0.cpp`：大端字节读写器 + AMF0 值类型（`Number`、`Boolean`、`String`、`Object`、`Null`、`EcmaArray`）与编解码函数，强制最大嵌套深度 `16` 与长度边界检查。
- `handshake.hpp / handshake.cpp`：简单握手状态机（`kWaitC0C1` → `kWaitC2` → `kDone`），独立输入缓冲最多暂存 `1 + 1536` 字节，完成后将同批到达的多余字节原样转交 Chunk 解析器。
- `chunk.hpp / chunk.cpp`：Chunk 解码器与编码器。解码器维护按 `csid` 索引的流状态表（限制单连接活跃 `csid` 上限为 `64`，防止恶意 `csid` 洪水耗尽内存），处理 1/2/3 字节 `csid`、fmt 0/1/2/3、扩展时间戳 `0xFFFFFF`、`Set Chunk Size`（入站允许 `1..65536`）和 `Abort`；单条控制/AMF0 消息上限 `64 KiB`，单条音视频消息上限 `2 MiB`。
- `stream_key.hpp / stream_key.cpp`：解析 `tcUrl` 与 `publish` 名称，规范化为 `(vhost, app, stream)`；去除 `?query`、`.flv`/`.m3u8`/`.ts` 后缀和首尾斜杠，拒绝空段、`..` 与 ASCII 控制字符（`< 0x20` 或 `0x7F`）。
- `registry.hpp / registry.cpp`：进程级 `PublishRegistry`，用短临界区 `std::mutex` 保护 `std::unordered_map<StreamKey, ActivePublisher>`：
  - `try_acquire(StreamKey) -> std::optional<std::uint64_t>`：流键空闲时分配单调递增的 `stream_generation` 并占位；已被占用返回 `std::nullopt`。
  - `release(const StreamKey&, std::uint64_t generation) -> bool`：仅当当前活跃项的 `generation` 匹配时移除，保证迟到的旧连接清理不会误删新发布者。
- `session.hpp / session.cpp`：实现 `Session` 接口，串联 `Handshake` → `ChunkDecoder` → 命令/控制/媒体分发；在 `on_close()` 中凭 `(stream_key, stream_generation)` 释放占位并输出脱敏统计日志（不含查询参数或原始负载）。

### 3. 为什么 M1.2 先用 `PublishRegistry` 互斥锁而非流归属线程路由

- **取舍**：`ARCHITECTURE.md` 规划在媒体层按流键哈希将发布、订阅、GOP 缓存串行化到流所属工作线程。M1.2 还没有订阅者和 GOP 缓存，流级共享状态仅在 `publish` 建立与连接关闭这两个低频事件点发生（每路推流各 1 次），不处于音视频帧热路径。
- **收益**：避免在尚无消费者时提前构建复杂的跨线程流路由框架；待 M1.3 引入 `MediaPacket` 与 GOP 缓存时，可直接把 `PublishRegistry` 演进或挂接到流归属线程。

### 4. 简单握手与 OBS 兼容性

- **选择**：仅实现 RTMP 1.0 简单握手（版本 `0x03`，S2 回显 C1），不实现复杂加密握手。OBS Studio、FFmpeg 与主流 RTMP 推流端均标准支持简单握手。
- **命令兼容**：OBS 推流时通常在 `connect` 后依次发送 `releaseStream`、`FCPublish`、`createStream`、`publish`，停推时发送 `FCUnpublish`、`deleteStream`。服务端对 `releaseStream` / `FCPublish` 返回对应 `_result`（若事务号非零），对 `FCUnpublish` / `deleteStream` 幂等释放发布占位，确保 OBS 推流与停推全流程无告警。

### 5. 缓冲与超时边界

- `Connection` 层单连接输出上限保持 `256 KiB`，写超时与空闲超时沿用命令行配置；持续推流期间有字节到达会刷新空闲期限。
- 协议层单条入站消息上限按类型区分：控制/AMF0/元数据消息 `64 KiB`，音频/视频消息 `2 MiB`。超限立即返回协议错误并关闭连接，避免单连接打爆内存。
- 日志仅输出事件类型、连接代次、规范化流键、流代次、消息计数和错误原因，不打印 `tcUrl` 原始查询串或原始字节负载。

## Risks / Trade-offs

- **高码率关键帧超过 2 MiB**：极高码率 4K 推流单帧可能接近上限；当前 M1 面向常规 1080p H.264/AAC 验证，`2 MiB` 足够覆盖且能限制单连接内存峰值，后续可按需调整为配置项。
- **移除 `--echo` 后进程测试迁移**：原有 `tests/process_test.py` 依赖 `--echo` 测启动/停机/慢读隔离。迁移策略：把纯 TCP 回显边界的进程级断言保留在 `network_tests`（C++ 进程内回环 + 注入回显桩），同时将 `tests/process_test.py` 升级为驱动 `--rtmp` 的真实启动、握手、发布冲突、断流重推与 2 秒限时停机测试。

## Verification Plan

1. **C++ 单元测试（GoogleTest）**：新增 `rtmp_tests`（独立字节样本覆盖 AC-01～AC-12 的握手、Chunk/扩展时间戳、AMF0、信令状态机、流键规范化与注册表并发/代次隔离），保留 `network_tests` 回归 M1.1 全部网络边界。
2. **Python 进程集成测试（CTest）**：更新 `tests/process_test.py`，覆盖 `--rtmp` 启动参数 Fail-Fast、端口占用、工作线程初始化失败、真实 TCP 驱动的 RTMP 握手/推流/同键互斥/断流重推与 2 秒限时停机（AC-13、AC-15、AC-16）。
3. **四套构建预设回归**：在 Linux/WSL 下全部通过 `build/debug`、`build/release`、`build/asan-ubsan`、`build/tsan` 四套预设的编译与 `ctest`，并验证 `BUILD_TESTING=OFF` 的 `build/server`。
4. **OBS Studio 独立互操作验收（AC-14）**：独立启动 `streamrelay --rtmp --port 1935`，用 OBS 推流 H.264/AAC，核对持续收包、第二路同键拒收、停推后重推与正常停机，记录 OBS 版本、参数和结果。
