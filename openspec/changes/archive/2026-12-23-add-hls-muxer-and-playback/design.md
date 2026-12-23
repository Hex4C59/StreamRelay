# Design: M2.2 HLS 切片与播放

## Context

- 当前架构中 `StreamHub` 负责按规范化 `stream_key` 与 `generation` 维护音视频配置、GOP 缓存和实时帧分发；`Worker` 通过 `SendQueue`（`SendUnit` + `sendmsg`）支持零拷贝大块发送。
- `AGENTS.md` 规定 `src/protocol/hls/` 负责 MPEG-TS、内存切片和 M3U8 索引，禁止修改共享原始帧，禁止调用 FFmpeg 或外部流媒体库。

## Goals / Non-Goals

- **Goals**:
  - 纯手写 Annex B、ADTS、PES、PAT/PMT（含 MPEG-2 CRC32）、PCR 与 188 字节 TS 包，所有字节序与校验和可通过独立解析器逐包验证。
  - 每路活跃流仅复用一次 TS 切片，发布后以 `std::shared_ptr<const std::vector<std::uint8_t>>` 只读共享给所有 HTTP 请求。
  - 先发布完整 TS 分片，再原子替换 M3U8 快照，绝不暴露尚未封存的半成品片段。
  - 滑动窗口淘汰旧分片时保留宽限期，且已开始的在途 HTTP 响应通过 `SendUnit::owner` 持有只读引用，直到发送完成或连接关闭。
  - 同一 `--http-port` 同时提供 HTTP-FLV 与 HLS，同一路推流可同时播放两种协议并跨越重新发布。
- **Non-Goals**:
  - 不实现多码率 Master Playlist（仅 Media Playlist）。
  - 不写本地磁盘文件（全内存切片）。

## Key Design Decisions

### 1. 关键默认参数
| 参数 | 默认值 | 说明 |
| --- | --- | --- |
| `target_duration_ms` | `2000 ms` | 目标片长（与 2 s GOP 对齐），达到后在下一个 IDR 边界切分 |
| `window_size` | `5` | M3U8 滑动窗口保留的活跃分片数量 |
| `grace_segments` | `3` | 移出 M3U8 窗口后仍可按 URL 下载的宽限分片数量 |
| `max_segment_bytes` | `8 MiB` | 单切片内存硬上限，超限时废弃异常片并等待下一 IDR 重同步 |
| TS PID 分配 | PAT `0x0000` / PMT `0x1000` / Video `0x0100` / Audio `0x0101` | PCR PID 固定复用 Video PID `0x0100` |

### 2. 码流与 MPEG-TS 封装细节
- **H.264 AVCC → Annex B**：按 `VideoConfig::nalu_length_size`（1/2/4 字节）逐个读取 NALU，先写入 `0x00 0x00 0x00 0x01` 起始码；对 IDR 帧在首个 NALU 前补齐当前 `VideoConfig` 中的所有 SPS 与 PPS（带 4 字节起始码）。
- **AAC → ADTS**：依据 `AudioConfig`（`audio_object_type`、`sampling_frequency_index`、`channels`）拼装 7 字节无 CRC ADTS 头（`syncword=0xFFF`, `ID=0`, `layer=0`, `protection_absent=1`, `profile=aot-1`, `aac_frame_length = 7 + raw_size`）。
- **90 kHz 时间戳与 PES**：`dts_90k = (dts_ms * 90) & 0x1FFFFFFFFULL`，`pts_90k = (pts_ms * 90) & 0x1FFFFFFFFULL`。视频 PES 统一携带 PTS + DTS（`PTS_DTS_flags = 0b11`，10 字节时间戳字段），音频 PES 携带 PTS（`PTS_DTS_flags = 0b10`，5 字节时间戳字段）。
- **PCR 与 188 字节对齐**：视频 IDR 的首个 TS 包设置 `adaptation_field`（`random_access_indicator = 1`, `PCR_flag = 1`, `pcr_base = dts_90k`, `pcr_ext = 0`）；尾包不足 184 字节时通过 `adaptation_field` 填充 `0xFF` 保证严格 188 字节对齐。
- **PAT / PMT 与 CRC32**：每片开头输出 1 个 PAT 包和 1 个 PMT 包（声明 H.264 `stream_type=0x1B` 与 AAC `stream_type=0x0F`），表尾附标准 MPEG-2 CRC32（poly `0x04C11DB7`, init `0xFFFFFFFF`, MSB-first）。

### 3. 切片状态机、发布原子性与重推处理
- `HlsManager` 作为 `StreamHub` 的旁路/观察者接入（或在 `main.cpp` 与 `StreamHub` 协同接入解帧后的 `MediaPacket` 及 `VideoConfig`/`AudioConfig`），按 `stream_key` 维护独立 `StreamHlsState`。
- **开片与封存**：收到首个合法视频 IDR（且已有 `VideoConfig`）后开启当前切片，记录 `start_dts_ms`；后续音视频帧写入当前 `TsMuxer`。当收到新 IDR 且 `(idr.dts_ms - start_dts_ms) >= target_duration_ms` 时，先封存旧片为不可变 `HlsSegment` 并写入分片表，再原子更新 `media_sequence`、`target_duration_sec`（不小于窗口内最大实际片长向上取整）与预渲染的 M3U8 文本快照。
- **异常超限与重同步**：若当前片字节数超过 `max_segment_bytes`，丢弃当前未封存数据、标记 `need_discontinuity = true`，等待下一合法 IDR 重开新片并在该新片前写入 `#EXT-X-DISCONTINUITY`。
- **重新发布（流代次变化）**：当同一 `stream_key` 出现新的 `generation` 时，若旧代次存在未封存有效切片则先封存发布（或丢弃不足 1 帧的空片），并标记 `need_discontinuity = true`，保留全局单调递增的 `media_sequence` 与分片编号，不输出 `#EXT-X-ENDLIST` 以便直播播放器跨重推继续拉流。

### 4. HTTP 统一路由与零拷贝响应
- 复用 `--http-port`，HTTP 会话解析请求头后按路径路由：
  - 路径以 `.m3u8` 结尾：解析规范化流键（支持 `/<app>/<stream>.m3u8` 与 `/<app>/<stream>/index.m3u8`），查询 `HlsManager::get_playlist(stream_key)`，命中则返回 `200 OK` + `Content-Type: application/vnd.apple.mpegurl` + `Cache-Control: no-cache` + CORS 头并发送后关闭；未就绪或不存在返回 `404 Not Found`。
  - 路径以 `.ts` 结尾：解析 `/<app>/<stream>/<seq>.ts` 得到规范化流键与分片号 `seq`，查询 `HlsManager::get_segment(stream_key, seq)`，命中则返回 `200 OK` + `Content-Type: video/mp2t` + `Content-Length` + CORS 头，并将不可变分片通过 `SendUnit`（`owner = segment->data`）零拷贝推入 `SendQueue` 发送后关闭；若发送超时或连接异常直接关闭，绝不拼接其他分片。
  - 其他合法 `/<app>/<stream>`（含 `.flv` 后缀）：保持原 `HttpFlvSession` 逻辑不变。

## Risks / Trade-offs

- **冷流首次请求 M3U8 返回 404**：HLS 播放器本身支持轮询重试，首个切片需要等满一个 GOP（约 2 s）才能封存，返回 404 符合标准 HLS 语义且不阻塞 Worker 线程。
- **单切片大小上限 8 MiB**：对于 2–10 Mbps 常见直播流（2 s 片约 0.5–2.5 MiB）足够充裕，同时防止恶意无 IDR 流无限增长内存。
