# single-stream-acceptance Specification

## Purpose

定义 StreamRelay M1.5 真实客户端（OBS Studio、VLC、flv.js）在不启动 LiveMesh 条件下的单路直播互通、断流重推隔离及热流/冷启动首帧基线的独立验收要求与度量口径。

## Requirements

### Requirement: 真实客户端单路互通

在不启动 LiveMesh 的条件下，StreamRelay SHALL 接受 OBS Studio 经 RTMP 推送的 H.264/AAC 单路直播，并让 VLC 与 flv.js 分别经 HTTP-FLV 正常播放。测试流使用可辨认的两段内容：场景 A 为红底、文字 `A`、440 Hz 音调；场景 B 为蓝底、文字 `B`、880 Hz 音调。播放器侧通过画面中心颜色和音频主频自动判别当前内容。每个场景对 VLC 和 flv.js 分别执行并记录。

#### Scenario: AC-03 热流中途加入
- **GIVEN** OBS 以场景 A 持续推流至少 10 秒，服务端已缓存元数据、音视频配置与当前 GOP
- **WHEN** 播放器请求 `http://127.0.0.1:8080/live/demo.flv`
- **THEN** 播放器显示首帧，首帧及后续 5 秒画面判别为 A，音频主频判别为 440 Hz
- **AND** 播放器无解码错误；服务端日志无该连接的异常断开

#### Scenario: AC-04 连续播放
- **GIVEN** OBS 以场景 A 持续推流
- **WHEN** 播放器连续播放 10 分钟
- **THEN** 渲染帧数不低于时长 × 帧率的 98%，任意相邻两帧显示间隔不超过 500 ms，播放期间无卡顿事件（flv.js 无 `waiting`，VLC 无重新缓冲）
- **AND** 记录丢帧数、最大帧间隔与服务端该连接的发送字节数

#### Scenario: AC-05 主动重连
- **GIVEN** OBS 以场景 A 持续推流
- **WHEN** 播放器连续执行 10 次“停止并销毁播放器 → 新建连接重新播放”
- **THEN** 10 次均显示首帧且判别为 A，无一次失败
- **AND** 服务端连接数在每次停止后回落，无遗留播放连接

#### Scenario: AC-06 断流后重新发布且不收到旧流内容
- **GIVEN** 播放器正在播放场景 A
- **WHEN** OBS 停止推流，切换到场景 B 后重新推流，随后播放器重新请求同一地址
- **THEN** 停流时已连接的播放器收到流结束（Chunked 终止块），记录两种播放器实际表现
- **AND** 停流期间的请求得到 `404`
- **AND** 重新发布后新订阅的首帧及之后 10 秒内的全部采样帧均判别为 B，音频主频为 880 Hz，没有任何一帧判别为 A 或出现 440 Hz
- **AND** 服务端日志显示新流代次比旧代次大 1

### Requirement: 热流首帧基线

StreamRelay SHALL 在同机回环、已有配置和可解码缓存的热流条件下，使 VLC 与 flv.js 各自从发起播放到首帧实际显示的耗时 P95 不超过 500 ms。首字节到达时间只作诊断。无缓存冷启动与等待首个 IDR 单列，不计入目标。

#### Scenario: AC-07 热流首帧 P95
- **GIVEN** OBS 以场景 A 持续推流至少 10 秒，参数固定为 1280×720、30 fps、x264 CBR 2500 kbps、关键帧间隔 2 秒、AAC 160 kbps 48 kHz
- **WHEN** 每种播放器在约定缓冲参数下各重复 30 次独立播放，每次新建播放器和 TCP 连接，间隔 1 秒
- **THEN** 每次记录 `t_request`（发起播放）、`t_first_byte`（诊断）与 `t_first_frame`（首帧显示），首帧耗时 = `t_first_frame - t_request`
- **AND** 每种播放器成功样本的 P95 ≤ 500 ms，失败（10 秒内未显示首帧）计入失败次数且不从分母中剔除
- **AND** 报告记录播放器版本、缓冲参数、码率、GOP 间隔、TCP 连接往返时间、失败次数及 P50/P95/最大值分布

#### Scenario: AC-08 冷启动与首个 IDR 等待单列
- **GIVEN** 服务端无该流
- **WHEN** 每种播放器在 OBS 开始推流后立即请求，重复 5 次
- **THEN** 分别记录首帧耗时、等待首个 IDR 的时间或 `404`/`504` 结果，单独列出，不计入 AC-07
