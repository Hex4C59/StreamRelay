# Design: M2.1 多观众共享与慢读恢复

## 1. 模块边界与职责划分

严格遵守 `AGENTS.md` 目录与依赖规范：

| 模块 | 新增/扩展职责 | 边界约束 |
| --- | --- | --- |
| `src/media/payload_pool.*` | 分级有界内存池、`PayloadRef` 只读共享句柄、分配/复制/在途/回收延迟统计 | 不依赖 `src/net/` 或协议层 |
| `src/media/slow_reader.*` | 高低水位判定、`kNormal`/`kWaitingIdr`/`kDisconnect` 状态机、恢复点音频过滤与配置重发决策 | 纯媒体决策，不操作 fd 或构造 HTTP 字节 |
| `src/net/send_queue.hpp`、`src/net/worker.*` | 分段分散写队列（`sendmsg` + `iovec`）、短写偏移推进、只清理未开始发送单元、跨线程批量任务投递 | 不理解 H.264/AAC/FLV 语义，只按不透明 `SendUnit` 与标志位管理发送边界 |
| `src/protocol/flv/muxer.*`、`http_session.*` | 将 `MediaPacket` 组装为“小块头 + 共享 `PayloadRef` 切片 + 小块尾”的 `SendUnit`，驱动 `SlowReaderPolicy` 并保持安全 Chunk 边界 | 不复制媒体负载字节；不修改共享 `PayloadRef` |

## 2. 有界内存池与只读负载引用

- **数据结构**：
  - `PayloadPool` 内部维护固定档位自由链表（`2 KiB`、`16 KiB`、`64 KiB`、`256 KiB`），由互斥锁保护，受 `max_total_bytes`（默认 `64 MiB`）总上限约束。
  - `PayloadView` / `PayloadPtr`：为保持现有 `MediaPacket::payload` 接口平滑过渡，提供 `PayloadBuffer`（包含指向池块或受限堆块的只读视图 `data()`/`size()` 及释放时间戳记录），由 `std::shared_ptr<const PayloadBuffer>` 持有。自定义 deleter 在引用计数归零时：
    1. 记录回收延迟（当前单调时钟 − 分配单调时钟，统计计数、总和与最大值）；
    2. 扣减 `in_flight_blocks` 与 `in_flight_bytes`；
    3. 若属于池档位块且池仍存活（经 `std::weak_ptr<PoolImpl>` 保护，防止进程退出析构顺序问题），归还至对应自由链表；否则直接释放内存。
- **接入冻结与零复制统计**：
  - `src/media/codec.cpp` 在完成 H.264/AAC/Metadata 校验后调用 `pool->allocate_copy(data, size)`（每帧仅接入冻结时拷贝 1 次）；此后在 `GopCache`、`StreamHub`、跨线程任务与每个 `HttpFlvSession` 发送队列中仅传递 `PayloadPtr`（引用计数 +1），**扇出负载复制次数恒为 0**。

## 3. 分散写发送队列与部分写入边界保护

- **发送单元 `SendUnit`**：
  - `prefix`（小块内联/短串，如 HTTP Chunk 长度行 + 11B FLV Tag Header，约 18–24 字节）；
  - `payload`（`std::shared_ptr<const void>` 生命周期句柄 + `const char* payload_data` + `std::size_t payload_size`，指向 `MediaPacket::payload` 原始切片，Script Tag 跳过 16B `@setDataFrame` 时仅偏移指针，不复制字节）；
  - `suffix`（小块内联/短串，如 4B `PreviousTagSize` + `\r\n`，6 字节）；
  - `offset`（当前单元已成功写出字节数，初值 `0`）；
  - `droppable`（是否允许在跳帧时清除：HTTP 响应头/FLV Header/终止块为 `false`，音视频 Tag 为 `true`）。
- **分散写（`sendmsg`）**：
  - 单次 `flush()` 最多聚合队首若干 `SendUnit`（上限 `IOV_MAX` 或 `32` 个 `iovec`）调用 `sendmsg(fd, &msg, MSG_NOSIGNAL)`，按实际返回值 `n` 顺序推进 `offset` 并弹出已完整写出的 `SendUnit`（同时释放其 `payload` 共享引用）。
- **部分写入保护**：
  - 当跳帧决策要求清理旧积压时，调用 `drop_pending_droppable()`：
    - 队首单元若 `offset > 0`（已向内核写出至少 1 字节），**绝对保留**直到完整写完；
    - 仅从队首之后（或队首 `offset == 0` 且 `droppable == true`）清除待发旧音视频单元，并立即扣减排队字节数、释放对应 `PayloadPtr`。

## 4. 跨线程批量分发与 Worker 本地慢读恢复

- **跨线程批量投递**：
  - 每次 `StreamHub` 扇出时，按目标 `Worker` 聚合待投递的共享包回调/任务（或向 `Inbox` 批量写入 `OutboundAction` 仅触发一次 `eventfd_write`），由目标 `Worker` 线程在单次唤醒中批量消费并执行对应 `Session` 的入队与状态机判定。
  - 每个任务仍携带 `ConnectionId`（槽位 + 代次），连接已关闭或槽位被复用时直接跳过并释放 `MediaPacket` 共享引用。
- **慢读状态机（在观众所属 Worker 线程串行执行）**：
  - 状态转换：
    1. `kNormal`：正常封装并追加 `SendUnit`；若 `queued_bytes > hard_limit_bytes` → `kDisconnect(kHardLimit)`；若 `queued_bytes > high_watermark_bytes` → 切换到 `kWaitingIdr`，记录 `wait_idr_since = now`，执行 `drop_pending_droppable()` 清除未开始发送的旧音视频包。
    2. `kWaitingIdr`：
       - 若收到新的音视频 Sequence Header，更新待重发的最新配置缓存（不直接入队）。
       - 若 `now - wait_idr_since > max_wait_idr_ms` → `kDisconnect(kIdrTimeout)`。
       - 丢弃非 IDR 视频帧与音频帧。
       - 当新真实 IDR 到达且 `queued_bytes <= low_watermark_bytes`：
         - 计算单调不回退恢复基准时间戳 `resume_dts = max(last_sent_dts_ms, idr.dts_ms)`；
         - 按序封装并入队当前最新视频配置、音频配置（时间戳取 `resume_dts`），随后入队该 IDR；
         - 记录 `audio_floor_dts_ms = idr.dts_ms`，丢弃恢复后到达且 `dts_ms < audio_floor_dts_ms` 的旧音频帧；
         - 切回 `kNormal`。
    3. 无论何种状态，若触发底层 `--write-timeout-ms` 或 `kDisconnect`，立即关闭连接、清空 `SendQueue`（释放全部在途 `PayloadRef`）并从 `StreamHub` 注销订阅。
