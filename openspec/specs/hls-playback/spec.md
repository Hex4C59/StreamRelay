# hls-playback Specification

## Purpose

定义 StreamRelay 的手写 HLS 切片与播放能力：涵盖 H.264 Annex B / AAC ADTS 码流转换、188 字节 MPEG-TS 复用（PAT/PMT + MPEG-2 CRC32、PES PTS/DTS、PCR 与 PID 连续计数）、基于 IDR 边界的内存切片与滑动 M3U8 窗口（含淘汰宽限、超限废弃与跨重新发布 `#EXT-X-DISCONTINUITY`），以及同一 HTTP 端口上与 HTTP-FLV 共存的零拷贝播放路由。

## Requirements

### Requirement: 音视频码流转换（H.264 Annex B 与 AAC ADTS）

HLS 协议层 SHALL 手写 H.264 AVCC 到 Annex B 及裸 AAC 到 ADTS 的转换逻辑，不得修改共享只读 `MediaPacket` 负载，不得调用外部库或命令行工具。

#### Scenario: AC-01 H.264 AVCC 转 Annex B 并在 IDR 前补齐 SPS/PPS
- **GIVEN** 已知合法的 `VideoConfig`（含 SPS、PPS 与 1/2/4 字节 `nalu_length_size`）以及包含多 NALU 的 IDR 与非 IDR 视频帧
- **WHEN** 调用 Annex B 转换器处理 IDR 帧与非 IDR 帧
- **THEN** 输出中每个 NALU 前均有 4 字节起始码 `00 00 00 01`，IDR 帧前自动补齐最新 SPS 与 PPS，非 IDR 帧不重复注入配置
- **AND** 输入共享只读 `MediaPacket.payload` 字节保持原样不变；遇到截断或非法 NALU 长度时明确返回失败

#### Scenario: AC-02 裸 AAC 帧封装 7 字节 ADTS 头
- **GIVEN** 已知 `AudioConfig`（如 AAC-LC 48 kHz 双声道）与一段裸 AAC 帧数据
- **WHEN** 调用 ADTS 封装器生成输出帧
- **THEN** 输出头部为 7 字节，syncword 为 `0xFFF`，`profile`、`sampling_frequency_index`、`channel_configuration` 与 13-bit `aac_frame_length`（`7 + raw_size`）与输入严格匹配

### Requirement: 手写 188 字节 MPEG-TS 复用与校验

HLS 协议层 SHALL 手写 MPEG-TS 复用器，生成严格 188 字节对齐的 TS 包，包含 PAT、PMT（含标准 MPEG-2 CRC32）、90 kHz PES 时间戳、PCR、适配字段填充及按 PID 维护的连续计数器。

#### Scenario: AC-03 PAT 与 PMT 包结构及 MPEG-2 CRC32 校验和正确
- **GIVEN** 新建一个 TS 切片并写入首帧数据
- **WHEN** 使用独立测试解析器逐包检查切片开头的 PAT（PID `0x0000`）与 PMT（PID `0x1000`）
- **THEN** 两个包长度均为 188 字节、同步字节均为 `0x47`、`payload_unit_start_indicator=1`
- **AND** PAT 指向 PMT PID `0x1000`，PMT 正确声明 H.264（`0x1B`, PID `0x0100`）与 AAC（`0x0F`, PID `0x0101`）且 `PCR_PID=0x0100`，两张表的 MPEG-2 CRC32 校验和均通过独立重算验证

#### Scenario: AC-04 PES 90 kHz 时间戳、PCR、连续计数器与 188 字节对齐
- **GIVEN** 一组含 B 帧（`PTS != DTS`）、大时间戳回绕及超过 16 个 TS 包的音视频帧序列
- **WHEN** 经 TS 复用器输出完整字节流并由独立解析器逐包校验
- **THEN** 总长度严格为 188 字节整数倍，所有包同步字节均为 `0x47`，各 PID 连续计数器按 `0..15` 连续递增回绕
- **AND** 视频 IDR 首包含合法 42-bit PCR 与 `random_access_indicator=1`，PES 中的 90 kHz PTS/DTS 解码值与输入毫秒时间戳换算值一致，尾包不足处由 `adaptation_field` 以 `0xFF` 正确填充

### Requirement: 内存切片管理、滑动 M3U8 与生命周期安全

HLS 切片管理器 SHALL 按 IDR 边界切分内存 TS 片段，遵循先发布完整分片再原子替换 M3U8 快照的顺序，保护在途下载不受窗口淘汰影响，并在异常超限或重新发布时正确标记不连续。

#### Scenario: AC-05 IDR 边界切分与先发布 TS 再原子更新 M3U8
- **GIVEN** 目标片长 `2000 ms`，发布者持续推送多个 2 s GOP 的 H.264/AAC 流
- **WHEN** 达到目标片长后下一个 IDR 到达并触发切分
- **THEN** 旧片在下一个 IDR 之前封存（前闭后开），该 IDR 归属新片开头且新片以 PAT+PMT 开始
- **AND** 每次 M3U8 更新时，列表中引用的所有分片均已完整存在于内存分片表，`#EXT-X-TARGETDURATION` 为不小于最大实际片长向上取整的整数，`#EXTINF` 反映实际片长，`#EXT-X-MEDIA-SEQUENCE` 随滑动窗口严格单调递增

#### Scenario: AC-06 滑动窗口淘汰与在途下载只读引用保护
- **GIVEN** 滑动窗口 `window_size=5`、淘汰宽限 `grace_segments=3`
- **WHEN** 持续产生超过 10 个分片使早期分片移出 M3U8 列表，同时一位观众在早期分片仍在窗口内时已取得其只读引用并缓慢读取
- **THEN** 移出 M3U8 但在宽限期内的分片仍可通过原 URL 下载；超过宽限期的新请求返回 `404 Not Found`
- **AND** 已开始的在途下载因持有分片只读引用仍可完整读完原数据，不会发生悬垂指针或数据被覆写

#### Scenario: AC-07 单切片超限丢弃与重同步不连续标记
- **GIVEN** 单切片硬上限 `max_segment_bytes` 设为较小值（如 `64 KiB`）且发布者发送超过该上限的无 IDR 长帧序列
- **WHEN** 当前未封存切片字节数超过上限，随后发布者发送一个新的合法 IDR 开启新片
- **THEN** 超限异常切片被废弃且不会发布到 M3U8
- **AND** 重新同步后发布的新切片在 M3U8 中带有 `#EXT-X-DISCONTINUITY` 标记，内存占用受控

#### Scenario: AC-08 跨流代次重新发布与不混入旧流数据
- **GIVEN** 一路活跃流已发布若干 HLS 分片，随后原发布者断开，新发布者以相同流键重新发布（流代次递增）
- **WHEN** 新流推送新的配置与 IDR 形成新切片
- **THEN** 新切片不混入旧代次未封存数据，M3U8 保持递增的 `media_sequence` 并在跨代次分片前输出 `#EXT-X-DISCONTINUITY`

### Requirement: 统一 HTTP 路由、零拷贝分片分发与双协议并发回归

服务 SHALL 在既有 `--http-port` 上同时支持 HTTP-FLV 与 HLS 请求路由，TS 分片通过只读引用零拷贝发送，且同一路推流同时播放 HTTP-FLV 与 HLS 时均能跨越重新发布。

#### Scenario: AC-09 统一 HTTP 端口同时路由 FLV、M3U8 与 TS 分片
- **GIVEN** 服务以 `--rtmp --port 0 --http-port 0` 启动且存在已生成 HLS 切片的活跃流 `__defaultVhost__/live/demo`
- **WHEN** 客户端分别请求 `/live/demo.flv`、`/live/demo.m3u8`（或 `/live/demo/index.m3u8`）、`/live/demo/<seq>.ts` 及不存在的分片/非法路径
- **THEN** `.flv` 走 HTTP-FLV 播放，`.m3u8` 返回 `200 OK` + `application/vnd.apple.mpegurl` + `Cache-Control: no-cache` + CORS 头，`.ts` 返回 `200 OK` + `video/mp2t` + `Content-Length` 并通过 `SendUnit` 零拷贝共享发送
- **AND** 不存在的流或过期分片返回 `404 Not Found`，路径穿越或非法请求返回 `400 Bad Request`，响应中途超限或阻塞超时直接关闭连接而不拼接其他分片

#### Scenario: AC-10 同流并行播放 HTTP-FLV 与 HLS 并跨越一次重新发布
- **GIVEN** 端到端进程测试启动真实 `streamrelay` 服务并推送一路 H.264/AAC RTMP 流
- **WHEN** 同时拉取该流的 HTTP-FLV 与 HLS（M3U8 + TS 分片），随后断开原发布者并重新发布第二代次流
- **THEN** 第一代次下 HTTP-FLV 输出完整 FLV 流且 HLS M3U8 与 TS 分片均通过 188 字节逐包与 CRC32 校验
- **AND** 重推后 HTTP-FLV 重新连接可收到第二代次流，HLS 持续轮询 M3U8 可看到带 `#EXT-X-DISCONTINUITY` 的新代次分片并正常下载

#### Scenario: AC-11 四套 CMake 预设与独立服务构建全量通过
- **GIVEN** 在 WSL2 Linux 下使用全部新增与既有测试
- **WHEN** 依次执行 `debug`、`release`、`asan-ubsan`、`tsan` 四套预设构建与 CTest，以及 `BUILD_TESTING=OFF` 的 `build/server` 独立构建
- **THEN** 全部单元测试与进程测试 100% 通过，新增代码在 `-Wall -Wextra -Wpedantic` 下零警告，ASan/UBSan/TSan 零报错

#### Scenario: AC-12 文档与 OpenSpec 严格校验同步
- **GIVEN** M2.2 全部功能与测试完成
- **WHEN** 更新 `README.md` 并运行 `openspec validate add-hls-muxer-and-playback --strict`
- **THEN** `README.md` 准确说明 HLS 播放地址、MIME 类型、缓存/窗口参数及重推行为，且 OpenSpec 严格校验零错误
