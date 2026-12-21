# Proposal

**StreamRelay M1.3 · 音视频解帧与 GOP 缓存**　Archived（2026-12-21 已验收并归档）。基于[已归档的 M1.2](../../../openspec/changes/archive/2026-12-21-add-rtmp-ingest/tasks.md#验证记录)（`467e1df`）。

## Why

M1.2 已经打通了 RTMP 推流接入、规范化流键与单发布者互斥，但当前收到的音频（type 8）、视频（type 9）和元数据（type 18）消息仅做统计后即被丢弃，尚无统一的媒体表示、随机访问点（IDR）识别和 GOP 缓存能力。M1.3 在 `src/media/` 建立独立的媒体解包、缓存与中途订阅模块，使后续 M1.4（HTTP-FLV 播放）和 M2.2（HLS 切片）能够直接共享同一套只读 `MediaPacket`、音视频配置和无损冷热衔接机制。

## What Changes

- 在 `src/media/` 下新增独立媒体库 `streamrelay_media`（严守 `AGENTS.md` 目录职责：不直接操作 socket/fd，不解析 RTMP 握手/Chunk，不生成 HTTP-FLV/HLS 协议包）：
  - **统一只读 `MediaPacket`**：封装轨道（Video / Audio / Data）、编码（H.264 / AAC / Metadata）、包类型（SequenceHeader / MediaFrame / Metadata）、真实 IDR 标志、`stream_generation`、单调递增包序号 `sequence`、展开后的 64 位毫秒 `dts_ms` / `pts_ms`、有符号 `cts_ms` 及不可变共享负载（`std::shared_ptr<const std::vector<std::uint8_t>>`）。同一帧在缓存与多路订阅间零复制共享。
  - **手写 H.264 / AAC 解包器与时间戳展开**：
    - 解析 RTMP/FLV Video 负载（AVC, CodecID=7）：从 `AVCPacketType=0`（`AVCDecoderConfigurationRecord`）提取 SPS、PPS 与 `nalu_length_size`；对 `AVCPacketType=1` 逐个校验 length-prefixed NALU，仅当内部实际包含 NALU Type 5（IDR Slice）时置 `is_idr = true`，同时解析有符号 24 位 `CompositionTime` 计算 `pts_ms = dts_ms + cts_ms`。
    - 解析 RTMP/FLV Audio 负载（AAC, SoundFormat=10）：从 `AACPacketType=0` 提取并校验 `AudioSpecificConfig`（AudioObjectType、采样率索引、声道数）；对 `AACPacketType=1` 提取裸 AAC 帧。
    - 独立保存 `@setDataFrame` / `onMetaData` 原始元数据负载。
    - 将 32 位 RTMP 毫秒时间戳按回绕窗口展开为 64 位单调时间戳。
  - **GOP 缓存与上限保护**：每路流维护当前元数据、当前视频/音频 Sequence Header、最近 1 个已闭合完整 GOP（前闭后开 `[IDR_prev, IDR_curr)`）和当前正在增长的 GOP。限制单路缓存总字节数与时长：超限时优先淘汰已闭合完整 GOP；若当前组自身超限则整组废弃并等待下一个 IDR，禁止从中间截断提供不可解码首帧。配置切换、时间线断裂或重新发布时废弃不兼容旧缓存。
  - **流中心（`StreamHub`）与中途加入订阅**：按规范化流键与 `stream_generation` 管理每路流状态和订阅者。热流订阅原子取得「元数据 + 当前音视频配置 + 当前 GOP 快照（至末包 `N`）」并登记从 `N+1` 起接收实时包，保证无丢包、无重复。冷流尚无可解码起点时限时等待，超时返回明确错误并清理订阅。
  - **RTMP 接入桥接**：在不引入 `src/protocol/rtmp/` 对 `src/media/` 反向依赖的前提下，通过回调将 M1.2 的推流开始、媒体消息与推流结束事件接入 `StreamHub`（在 `src/main.cpp` 完成装配）。对外 `--rtmp` 启动参数与日志脱敏契约保持不变。
- **非目标**：本次不做 HTTP-FLV 封装与网络播放（M1.4）、VLC/flv.js 实机播放与首帧统计（M1.5）、有界内存池与按 GOP 跳帧慢读恢复（M2.1）、HLS/TS 切片（M2.2）、H.265/Opus、转码或 LiveMesh 联调。

**待集中确认的建议参数**
- 单路流 GOP 缓存上限：默认总字节上限 `16 MiB`、单组/总时长上限 `10000 ms`（10 秒），可在构造参数中配置以便单测覆盖边界。
- 冷流等待首个可解码起点（有效视频配置 + 真实 IDR）的默认超时：`5000 ms`（5 秒），支持按订阅单独指定。
- 时间线断裂阈值：展开后 `dts_ms < last_dts_ms` 或单步正向跳变超过 `10000 ms` 判定为时间线断裂并废弃旧缓存；32 位时间戳正常回绕（`0xFFFFFFFF -> 0x00000000` 附近）平滑展开不误判。
- 可解码起点判定：已收到有效视频配置（SPS/PPS）且当前 GOP 起点为真实 IDR；音频配置存在时随视频配置一并下发，纯视频流不阻塞等待音频配置。

## Capabilities

### New Capabilities

- [`media-gop-cache`](specs/media-gop-cache/spec.md)　手写 H.264/AAC 解包、只读共享 `MediaPacket`、GOP 缓存上限与失效策略、热流中途订阅无缝衔接、冷流限时等待及 RTMP 媒体桥接，覆盖 AC-01 至 AC-12。

### Modified Capabilities

无（M1.2 的 `server-lifecycle`、`tcp-connections` 与 `rtmp-ingest` 对外契约保持不变）。

## Impact

- 新增 `src/media/`（`packet.hpp`、`codec.hpp/.cpp`、`gop_cache.hpp/.cpp`、`stream_hub.hpp/.cpp`）及 `tests/media_test.cpp`。
- 轻量扩展 `src/protocol/rtmp/session.hpp/.cpp`（增加可选发布生命周期回调以便通知停流，不引入对 `src/media/` 的头文件依赖）与 `src/main.cpp`（装配 `StreamHub`）、`CMakeLists.txt`、`README.md`。
- 不修改 `live-mesh` 仓库；不改变现有 `--rtmp` 启动契约，M1.1 与 M1.2 全部自动化测试保持回归。
