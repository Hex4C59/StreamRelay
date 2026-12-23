# Change: 实现 M2.2 HLS 切片与播放（Annex B / ADTS / PES / TS / M3U8）

## Why

StreamRelay 已完成 RTMP 推流接入、有界分级内存池、GOP 缓存与零拷贝 HTTP-FLV 播放（M1–M2.1），但尚不支持面向移动端与跨平台播放器的 HLS（HTTP Live Streaming）协议。按 `ROADMAP.md` M2.2 规划，需要在不引入 FFmpeg 或外部媒体库的前提下，手写完整的 MPEG-TS 复用与内存切片链路，复用统一 HTTP 端口同时对外提供 HTTP-FLV 与 HLS 播放出口。

## What Changes

1. **手写音视频码流转换（`src/protocol/hls/bitstream.hpp/.cpp`）**：
   - 将 H.264 AVCC（长度前缀）NALU 转为 Annex B（`00 00 00 01` 起始码），并在每个随机访问点（IDR）前补齐最新 SPS/PPS，绝不修改共享只读 `MediaPacket` 负载。
   - 为裸 AAC 帧依据 `AudioConfig` 生成 7 字节 ADTS 头。
2. **手写 188 字节 MPEG-TS 复用器（`src/protocol/hls/ts_muxer.hpp/.cpp`）**：
   - 手写 PAT（PID `0x0000`）、PMT（PID `0x1000`）及标准 MPEG-2 CRC32 校验和。
   - 手写 90 kHz 时间戳换算、PES 头（视频 PTS/DTS、音频 PTS）、42-bit PCR 适配字段、188 字节填充与按 PID 维护的 4-bit 连续计数器。
   - 每个切片开头强制写入 PAT + PMT，视频 IDR 标记 `random_access_indicator`。
3. **内存切片管理器与滑动 M3U8（`src/protocol/hls/hls_manager.hpp/.cpp`）**：
   - 订阅或接入媒体流，每路流仅生成一份只读 TS 切片（发布后不可变，多观众零拷贝共享）。
   - 达到目标片长后在下一个 IDR 边界前闭后开封存旧片，先发布完整 TS 再原子替换 M3U8 快照。
   - 维护滑动窗口与淘汰宽限期，确保在途下载持有只读引用不受淘汰影响；单切片超限时废弃异常片并在重新同步后标记 `#EXT-X-DISCONTINUITY`；支持跨流代次重新发布。
4. **统一 HTTP 播放路由（`src/protocol/flv/` 与 `src/main.cpp`）**：
   - 在现有 `--http-port`（默认 `8080`）上按路径后缀分发：
     - `GET /<app>/<stream>.flv` → HTTP-FLV 播放（保持现有行为不变）
     - `GET /<app>/<stream>.m3u8` / `/<app>/<stream>/index.m3u8` → HLS 播放列表（`application/vnd.apple.mpegurl`）
     - `GET /<app>/<stream>/<seq>.ts` → 只读 TS 分片下载（`video/mp2t`，通过 `SendUnit` 零拷贝发送，阻塞超限直接断连不拼片）

## Non-Goals

- 不包含 LL-HLS（Low-Latency HLS）、fMP4/CMAF 分片、AES-128 加密或磁盘持久化切片。
- 不包含 M3 Edge-Origin 按需回源或千级并发压测工具。
- 不改变既有 RTMP 推流与 HTTP-FLV 播放契约及 M1.5/M2.1 行为。

## Impact

- Affected specs:
  - 新增 `hls-playback`
- Affected code:
  - `src/protocol/hls/`（新增 `bitstream.hpp/.cpp`、`ts_muxer.hpp/.cpp`、`hls_manager.hpp/.cpp`）
  - `src/protocol/flv/http_session.hpp/.cpp`（或新增薄 HTTP 路由分发层）
  - `src/main.cpp`、`CMakeLists.txt`、`README.md`
  - `tests/hls_test.cpp`（新增）、`tests/process_test.py`（新增 FLV + HLS 并行播放与跨重推用例）
