# Proposal

**StreamRelay M2.1 · 多观众共享与慢读恢复**　Draft 草案，待集中确认。基于[已归档的 M1.5](../archive/2026-12-23-verify-single-stream-playback/tasks.md#验证记录)（`18a440e`）。

## Why

M1 已经打通了 OBS RTMP 推流到 VLC / flv.js HTTP-FLV 播放的单路直播链路并完成了 M1.5 基线验收，但当前实现存在三个直接制约多观众并发与弱网体验的瓶颈：

1. **逐观众整帧复制**：`HttpFlvSession` 在扇出回调里为每位观众重新分配 `std::string` 并把完整视频/音频负载拷贝进 FLV Tag、HTTP Chunk、跨线程 `OutboundTask` 和扁平发送缓冲区，负载复制次数随观众人数线性增长。
2. **无界堆分配与缺少回收计量**：`MediaPacket` 负载直接通过 `std::make_shared<std::vector<uint8_t>>` 从系统堆分配，缺少有界内存池、在途字节/块数统计以及归还延迟观测。
3. **慢观众只能粗暴断开**：扁平发送缓冲区无法感知 Tag/Chunk 边界，积压超过硬上限或写超时就只能直接断开，不能在保留已部分发送块的前提下按 GOP 跳帧并从下一个真实 IDR 恢复。

M2.1 引入有界内存池、只读共享负载引用、分散写（`sendmsg`/`writev`）零复制发送队列、跨线程批量分发，以及高低水位 + 按 GOP 跳帧恢复 + 配置重发，在不影响正常观众的前提下让限速观众能够从可解码 IDR 恢复或被明确断开，并确保断开后在途引用与内存池占用归零。

## What Changes

- **有界内存池与只读负载引用（`src/media/payload_pool.hpp/.cpp`、`src/media/packet.hpp`）**：
  - 实现分级有界内存池 `PayloadPool`（默认分级块 `2 KiB` / `16 KiB` / `64 KiB` / `256 KiB`，默认总容量硬上限 `64 MiB`，全部可配置便于单测验证池满与回收）。
  - `PayloadRef` 通过定制 deleter 绑定池块生命周期；在最后一个持有者（GOP 缓存、跨线程队列、所有观众发送队列）释放前，底层块绝不提前复用。
  - 统计并导出每帧负载分配次数、池命中次数、回退/拒绝次数、扇出负载复制次数、在途引用块数/字节数与块回收延迟（纳秒级）。
- **分散写零复制发送队列与跨线程批量分发（`src/net/send_queue.hpp`、`src/net/connection.hpp`、`src/net/inbox.hpp`、`src/net/worker.*`）**：
  - 为流媒体连接增加分段只读发送队列（`SendUnit`）：每个 HTTP-FLV Chunk 封装为独立单元（小块栈/短缓冲头 `chunk-size\r\n + 11B FLV Tag Header` + 共享只读 `PayloadRef` 切片 + 小块尾 `4B PreviousTagSize + \r\n`），通过 Linux `sendmsg(..., MSG_NOSIGNAL)` 分散写发送，短写严格推进当前单元偏移 `offset`，完整写完后才弹出并释放 `PayloadRef`。
  - 扩展 `Inbox` / `Worker` 支持跨线程共享帧批量投递（同一帧面向同 `Worker` 内多个观众共享同一 `PayloadRef`，减少拷贝与 `eventfd` 唤醒次数），同时保留 `ConnectionId`（槽位 + 代次）校验与既有 `network_tests` 16/16 回归。
- **高低水位、按 GOP 跳帧、配置重发与持续阻塞断开（`src/media/slow_reader.hpp/.cpp`、`src/protocol/flv/http_session.*`）**：
  - 在 `src/media/` 实现慢读决策状态机（`kNormal`、`kWaitingIdr`、`kDisconnect`），在 `src/protocol/flv/` 维护安全发送边界。
  - **高水位进入等待 IDR**：当观众排队字节超过软阈值（高水位，默认 `512 KiB`）时进入 `kWaitingIdr`；**若队首 Chunk 已部分发出（`offset > 0`），必须保留并完整写完该 Chunk**，仅清除其后尚未开始发送的旧音视频单元，暂停追加依赖帧。
  - **低水位 + 新 IDR 恢复**：当积压降至低水位（默认 `128 KiB`）且新真实 IDR 到达时，先重发当前匹配的音视频 Sequence Header，再从该 IDR 恢复输出，丢弃早于恢复点的音频，保持输出时间线单调递增或持平。
  - **持续阻塞硬断开**：若排队超过硬上限（默认 `2 MiB`）、触发写超时（`--write-timeout-ms`，默认 `5000 ms`）或处于 `kWaitingIdr` 超过最大等待时长（默认 `10000 ms`），立即断开该慢观众并输出明确原因日志，释放其在途全部 `PayloadRef`。
- **可复现对比验证（`tests/pool_slow_reader_test.cpp` + M1.5 基线复测）**：
  - 新增自动化单测与并发压测，覆盖零复制扇出、池满有界与回收、Tag 部分写入时跳帧边界、配置重发与时间线连续、限速观众恢复与持续阻塞断开、四套 CMake 预设（`debug` / `release` / `asan-ubsan` / `tsan`）全绿。
  - 在 M1.5 同款实流基线下复测 HTTP-FLV 播放，确认无回归。

**待集中确认的建议参数**
- 内存池默认分级块大小：`2 KiB`、`16 KiB`、`64 KiB`、`256 KiB`；默认全局总字节硬上限：`64 MiB`（超单块最大档位但未超总上限的超大帧走受限堆块计入总字节，超总上限则拒绝分配并记录计数）。
- HTTP-FLV 慢读水位默认值：
  - 低水位（`low_watermark_bytes`）：`128 KiB`
  - 软阈值 / 高水位（`high_watermark_bytes`）：`512 KiB`
  - 硬上限（`hard_limit_bytes`）：`2 MiB`（与 M1.4 保持一致）
  - 等待恢复 IDR 最长容忍时长（`max_wait_idr_ms`）：`10000 ms`（同时受 `--write-timeout-ms` 默认 `5000 ms` 写阻塞兜底）
- 批量分发边界：跨线程每次投递仍共享不可变 `MediaPacket`（内含 `PayloadRef`），在观众所属 `Worker` 线程内执行每条连接的水位判定、跳帧清理与 FLV 头/尾分散写拼装，避免跨线程读写连接状态。

## Non-Goals

- 不做 M2.2 HLS/TS 切片与 M3U8 发布。
- 不做 M3.1 Edge-Origin 回源与 M3.2 千级压测工具。
- 本次不修改 M1.5 已归档的 VLC 热流首帧策略（保持与 M1.5 基线可比性）。

## Capabilities

### New Capabilities

- [`memory-pool-and-slow-reader`](specs/memory-pool-and-slow-reader/spec.md)　有界分级内存池、只读负载引用计数与回收指标、分散写零复制扇出、跨线程批量分发、高低水位按 GOP 跳帧恢复、Tag 部分写入边界保护与配置重发，覆盖 AC-01 至 AC-12。

### Modified Capabilities

- [`http-flv-playback`](specs/http-flv-playback/spec.md)　更新“跨线程代次安全投递与慢观众隔离”需求，明确 HTTP-FLV 发送路径采用共享只读负载与分散写，慢观众在软阈值先按 GOP 跳帧恢复，仅在超硬上限、写超时或长期无 IDR 时断开。

## Impact

- 新增：`src/media/payload_pool.hpp/.cpp`、`src/media/slow_reader.hpp/.cpp`、`src/net/send_queue.hpp`、`tests/pool_slow_reader_test.cpp`。
- 修改：`src/media/packet.hpp`、`src/media/codec.*`、`src/media/stream_hub.*`、`src/net/{session,connection,inbox,worker,server}.*`、`src/protocol/flv/{muxer,http_session}.*`、`src/main.cpp`、`CMakeLists.txt`、`tests/process_test.py`、`README.md`。
