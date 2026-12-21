# Design

## Context

[StreamRelay M1.2](../../../openspec/changes/archive/2026-12-21-add-rtmp-ingest/tasks.md#验证记录)（`467e1df`）已交付完整的手写 RTMP 推流协议栈、`StreamKey` 规范化与 `PublishRegistry` 单发布者互斥，并通过 `MediaObserver` 暴露了 `(StreamKey, generation, RtmpMessage)` 原始回调。

按 `AGENTS.md` 目录职责约束：
- `src/protocol/rtmp/` 负责握手、分块、命令与媒体接入，**不得**管理观众列表或 GOP。
- `src/media/` 负责 `MediaPacket`、解包、缓存、订阅与代次生命周期，**不得**直接操作 fd、解析 RTMP 协议或生成 HTTP-FLV/TS 协议包。

## Goals / Non-Goals

- **Goals**
  - 在 `src/media/` 下实现零外部媒体库依赖的 H.264/AAC 解包器、只读共享 `MediaPacket`、有界 GOP 缓存与 `StreamHub` 订阅分发中心。
  - 确保热流中途加入能原子取得「元数据 + 音视频配置 + 当前 GOP 快照（至 `N`）」并无缝衔接实时帧 `N+1`，杜绝丢包与重复。
  - 确保冷流无可用起点时支持限时等待与自动注销，超限/配置切换/时间线断裂/重新发布时正确废弃旧缓存且隔离旧代次事件。
  - 通过轻量回调将 M1.2 的 RTMP 推流会话装配到 `StreamHub`，保持模块边界清晰且不破坏已有 `--rtmp` 契约。
- **Non-Goals**
  - 不在本阶段实现 HTTP-FLV 封装、网络发送队列与慢读断开（M1.4）。
  - 不在本阶段实现有界内存池和按 GOP 跳帧恢复（M2.1）；M1.3 先采用 `std::shared_ptr<const std::vector<std::uint8_t>>` 作为不可变共享负载，确保扇出零复制且接口兼容 M2.1 替换。
  - 不引入跨 Reactor 线程迁移或复杂 Actor 框架；先用清晰的流级锁保证线程安全，待 M1.4/M2 结合 HTTP-FLV 发送队列按需接入流所属 Reactor 投递。

## Decisions

### 1. 模块划分与文件组织（`src/media/`）

| 文件 | 职责 |
| --- | --- |
| `src/media/packet.hpp` | `Track`、`Codec`、`PacketKind`、`PayloadPtr`（`std::shared_ptr<const std::vector<std::uint8_t>>`）、`MediaPacket`、`VideoConfig`、`AudioConfig` |
| `src/media/codec.hpp/.cpp` | `TimestampUnwrapper`（32 位回绕展开至 64 位）、`MediaDemuxer`（手写解析 FLV/RTMP Video/Audio/Data 原始负载为 `MediaPacket`，提取 SPS/PPS/`nalu_length_size` 与 AAC `AudioSpecificConfig`，逐个校验 length-prefixed NALU 并识别真实 IDR） |
| `src/media/gop_cache.hpp/.cpp` | `GopCache`（维护最新元数据、视频/音频配置、最近 1 个已闭合完整 GOP 与当前 GOP、字节数/时长上限淘汰、配置切换与时间线断裂废弃、生成热流快照） |
| `src/media/stream_hub.hpp/.cpp` | `StreamHub`（按规范化流键字符串管理多路流，处理 `on_publish_start` / `on_media_packet` / `on_publish_stop` 代次隔离、热流订阅原子快照+实时回调、冷流限时等待与 `unsubscribe`） |

**替代方案与取舍**：
- 曾考虑把 FLV/RTMP VideoTag/AudioTag 解包放进 `src/protocol/rtmp/`。但 `ARCHITECTURE.md` 明确指出未来 Edge 节点从 HTTP-FLV 回源解封装后的 Video/Audio Tag 负载格式与 RTMP type 8/9 负载完全一致，将 `MediaDemuxer` 放在 `src/media/codec.*` 可直接供 Origin（RTMP）与 Edge（HTTP-FLV）共用，避免重复实现。

### 2. 真实 IDR 识别与 H.264/AAC 校验规则

- **H.264 VideoTag 负载**：
  - 至少 5 字节：`byte[0]` 低 4 位 `codec_id == 7`（AVC）；`byte[1]` 为 `avc_packet_type`（`0` 配置、`1` NALU、`2` 结束）；`byte[2..4]` 为大端有符号 24 位 `CompositionTime`（`cts_ms`，符号扩展至 `int32_t`）。
  - `avc_packet_type == 0`：`AVCDecoderConfigurationRecord` 至少 7 字节，`configurationVersion == 1`，`nalu_length_size = (byte[4] & 0x03) + 1`（只允许 1、2、4，拒绝 3）；解析 `numOfSequenceParameterSets = byte[5] & 0x1F` 个 SPS（各 2 字节大端长度 + 负载）和 `numOfPictureParameterSets` 个 PPS；要求至少 1 个非空 SPS 与 1 个非空 PPS，且总长不越界。
  - `avc_packet_type == 1`：必须先有有效视频配置；循环按 `nalu_length_size` 读取大端长度 `len`，检查 `len > 0` 且不超出剩余字节；取首字节 `nalu_type = nalu[0] & 0x1F`，当且仅当任一 NALU 的 `nalu_type == 5` 时置 `is_idr = true`。
- **AAC AudioTag 负载**：
  - 至少 2 字节：`byte[0] >> 4 == 10`（AAC）；`byte[1]` 为 `aac_packet_type`（`0` 配置、`1` 裸帧）。
  - `aac_packet_type == 0`：`AudioSpecificConfig` 至少 2 字节，解析 `audioObjectType`（高 5 位，要求非 0）、`samplingFrequencyIndex`（接下来 4 位，若为 `0x0F` 则需额外 24 位显式采样率，且采样率非 0）与 `channelConfiguration`（接下来 4 位，允许 `1..7`）。
  - `aac_packet_type == 1`：至少 1 字节裸帧数据，关联当前音频配置。
- **元数据（type 18）**：保留原始负载作为 `Track::kData` / `PacketKind::kMetadata` 只读包，不改变字节内容，供后续 HTTP-FLV Script Tag 直接复用。

### 3. GOP 缓存、快照衔接与上限策略

- **数据结构**：
  - `metadata_`：最新元数据 `MediaPacket`（可选）。
  - `video_config_` / `audio_config_`：当前有效音视频 Sequence Header（含原始配置字节，用于字节级比对是否发生配置切换）。
  - `completed_gop_`：最近 1 个已闭合完整 GOP（`std::vector<MediaPacket>` + `bytes` + 起止 `dts_ms`）。
  - `current_gop_`：从最新真实 IDR 开始的当前组（`std::vector<MediaPacket>` + `bytes` + 起止 `dts_ms` + `has_idr`）。
- **热流判定与快照**：
  - 当且仅当 `video_config_.has_value() && current_gop_.has_idr && !current_gop_.packets.empty()` 时，流处于可解码热流态。
  - 新订阅在流互斥锁保护下一次性取走：
    1. `metadata_`（如有）
    2. `video_config_` 与 `audio_config_`（如有）
    3. `current_gop_.packets` 的浅拷贝（仅复制 `MediaPacket` 元数据与 `PayloadPtr` 引用计数，不复制负载字节），并记录末包序号 `N = last_sequence`。
    4. 同时把该订阅者登记到活跃订阅表（`next_expected_seq = N + 1`）。
  - 锁外（或按序回调）先把快照按序交付订阅者，随后同一流后续写入的 `N+1, N+2...` 严格按序号递送，彻底杜绝丢包与重复。
- **冷流限时等待**：
  - 若订阅时流尚未达到热流态，把订阅者加入该流的 `waiters_` 列表并登记截止时间（或配合 `std::condition_variable` / 可插拔定时检查，支持同步阻塞等待接口 `subscribe_wait` 与异步回调注册 `subscribe` 两种用法，M1.3 单元测试可直接验证阻塞等待超时与即时唤醒，M1.4 网络事件循环则使用非阻塞回调 + 现有 `timerfd`）。
  - 一旦流收到有效视频配置与首个真实 IDR，立即将快照交付所有未超时等待者并提升为活跃订阅者；若超时仍未就绪或流已结束，从 `waiters_` 移除并返回 `SubscribeStatus::kTimeout` / `kStreamEnded`。
- **上限与失效**：
  - 每次追加帧后检查 `total_bytes > max_cache_bytes` 或 `duration_ms > max_cache_duration_ms`：
    - 若 `completed_gop_` 非空，先清空 `completed_gop_`。
    - 若清空后 `current_gop_` 仍超限，则整组清空 `current_gop_`（`has_idr = false`），流退回等待下一 IDR 状态，绝不从中间截断。
  - 配置字节变化、展开后 `dts_ms < last_dts_ms` 或 `dts_ms - last_dts_ms > max_timestamp_gap_ms` 时，立即清空 `completed_gop_` 与 `current_gop_` 并重置可解码状态，等待下一 IDR。

### 4. RTMP 桥接与代次隔离

- 在 `src/protocol/rtmp/session.hpp` 保持 `MediaObserver` 不变或补充极简 `PublishLifecycleCallback`（`on_publish_start(key, gen)` / `on_publish_stop(key, gen)`），不引入任何 `src/media/` 头文件。
- 在 `src/main.cpp` 将 `RtmpSession` 桥接到共享 `StreamHub`：
  - `on_publish_start(key, gen)` → `hub.on_publish_start(key.to_string(), gen)`（重置该流解包器与缓存并绑定新代次 `gen`）。
  - `MediaObserver(key, gen, msg)` → 经 `MediaDemuxer` 解包后写入 `hub.on_media_packet(key.to_string(), gen, packet)`（解包失败仅记脱敏错误并忽略坏包或按策略处理，不崩溃进程）。
  - `on_publish_stop(key, gen)` → `hub.on_publish_stop(key.to_string(), gen)`（仅当 `gen` 匹配当前代次时标记流结束并通知订阅者，迟到的旧代次停流被忽略）。

## Verification Plan

1. **单元测试（`tests/media_test.cpp`，注册为 CTest `media_tests`）**：
   - 使用独立手工构造的二进制样本覆盖 AC-01 至 AC-11（含 H.264 SPS/PPS/NALU/IDR/有符号 CTS、AAC Config/裸帧、32 位时间戳回绕、零复制指针地址校验、GOP 封存替换、热流快照无缝衔接、冷流等待唤醒与超时、字节/时长超限淘汰与整组废弃、配置切换/时间线断裂/重推/旧代次隔离、RTMP 会话桥接）。
   - 多线程压力用例覆盖 AC-12（并发推流、中途订阅、退订、超时与代次切换）。
2. **全量回归**：
   - 在 WSL2 Linux 下运行 `debug`、`release`、`asan-ubsan`、`tsan` 四套 CMake 预设全量 CTest（含 `network_tests`、`rtmp_tests`、`media_tests`、`process_lifecycle`），以及 `BUILD_TESTING=OFF` 的 `build/server` 独立编译与黑盒进程测试。
