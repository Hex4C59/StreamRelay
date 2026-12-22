# Design

## Context

M1.4（`744ef06`）的服务端在 `--rtmp` 下同时监听 RTMP `127.0.0.1:1935` 与 HTTP-FLV `127.0.0.1:8080`。本机 WSL2 为 mirrored 网络模式，冒烟检查已确认 Windows 侧 `127.0.0.1` 可直达 WSL 内的回环监听（curl 首字节 2.5 ms）。OBS 33.0.3 与 Chrome 159 已安装，VLC 未安装。

M1.5 主要是验证工作。唯一的服务端代码改动是冒烟中发现的 Script Tag 缺陷，其余新增内容都是 `tools/` 下的测试工具，服务端运行时不依赖它们。

## Decisions

### 1. 网络环境：同机 WSL2 mirrored 回环

路线图写的是“局域网”。服务端当前只绑定 `127.0.0.1`，跨机测试需要新增监听地址参数（启动契约变化），且需要第二台机器。本次采用同机：OBS、VLC、Chrome 在 Windows，服务端在 WSL2，经 mirrored 回环通信。报告如实记录 TCP 连接往返时间，并把“跨机局域网”列为未验证项。

- **备选**：增加 `--bind` 参数做跨机测试。代价是扩大范围、改动启动契约，且机器条件未知。可在 M2 前另行立项。

### 2. 测试内容可自动判别

场景 A/B 用纯色背景（红 `#FF0000` / 蓝 `#0000FF`）加大号文字和不同频率的循环音调。播放器侧：

- **画面**：取首帧及后续采样帧中心 64×64 区域的平均 RGB，R 明显占优判为 A，B 明显占优判为 B，否则记为“未判别”。
- **声音**：对 PCM 窗口用 Goertzel 算法比较 440 Hz 与 880 Hz 能量，比值 ≥ 10 判定为对应音调。

相比人工观看，这样可重复，并能在“新订阅不得收到旧流内容”这类场景中逐帧检查。人工观看仍作为补充，并保存截图。

### 3. 首帧测量口径

| 播放器 | `t_request` | `t_first_frame` | `t_first_byte`（诊断） | 缓冲参数 |
| --- | --- | --- | --- | --- |
| flv.js 1.6.2 + Chrome | 调用 `createPlayer` 前的 `performance.now()` | `<video>` 第一次 `requestVideoFrameCallback` 的 `expectedDisplayTime`（合成器呈现时刻） | Resource Timing 的 `responseStart` | `isLive: true`，`enableStashBuffer: false` |
| VLC 3.0.x（libvlc） | 调用 `libvlc_media_player_play` 前的单调时钟 | 第一次视频显示回调（vmem `display`，即 VLC 时钟按 PTS 送显的时刻） | 不可得，标“未测” | `--network-caching=300`（主判定），另以默认 1000 ms 跑一组作参考 |

VLC 使用显示回调而非系统窗口，因此不含操作系统合成延迟（约一帧）。报告会注明这一点。VLC 默认 1000 ms 缓存本身就可能超过 500 ms 目标，所以主判定采用常见的低延迟配置，默认配置仅作参考。

- **备选**：屏幕录像逐帧比对时间码。最接近人眼，但需要高速采集和人工标注，30 × 2 次成本过高。
- **备选**：只用首字节时间。路线图明确规定这种情况标为“未测”，不予采用。

### 4. OBS 自动化

OBS 33 内置 obs-websocket v5。启用其服务（端口 4455，沿用现有密码，只监听本机）后，`obs_control.mjs` 使用 Node 24 内置的 `WebSocket` 完成鉴权和请求，不引入 npm 依赖。脚本创建专用配置文件 `StreamRelay-M15`（自定义 RTMP `rtmp://127.0.0.1:1935/live`，推流码 `demo`；x264 CBR 2500 kbps，关键帧间隔 2 秒，720p30；AAC 160 kbps 48 kHz）与场景集合 `StreamRelay-M15`，不修改现有“未命名”配置。

- **代价**：需要修改 OBS 的 websocket 配置（`server_enabled: true`）并重启 OBS。验收后可以关闭。

### 5. 工具与产物位置

| 路径 | 说明 |
| --- | --- |
| `tools/prepare_players.ps1` | 下载并校验 VLC 便携 zip 与 flv.js tgz，解压到 `.cache/players/`（已被 Git 忽略）。版本与 SHA-256 在实施时固定，写入脚本 |
| `tools/m15_assets.py` | 生成 `.cache/m15/tone_440.wav`、`tone_880.wav` |
| `tools/obs_control.mjs` | 子命令 `setup`、`scene A|B`、`start`、`stop`、`status` |
| `tools/flvjs_probe.html`、`tools/m15_web_server.mjs` | 本地 HTTP 服务（仅 `127.0.0.1`）提供页面和 flv.js，接收结果并写入 JSONL |
| `tools/vlc_probe.py` | 子命令 `first-frame`、`continuous`、`reconnect`、`republish-watch`，输出 JSONL |
| `tools/m15_report.py` | 汇总统计与判定，输出 Markdown 片段 |
| `test-results/m15/<日期时间>/` | 原始 JSONL、服务端日志、截图（Git 忽略） |
| `docs/m1.5-acceptance.md` | 脱敏后的验收报告（入库） |

### 6. Script Tag 修复位置

修复放在 `src/protocol/flv/muxer.cpp`，即写 Tag 时跳过前缀，不复制也不修改共享负载。规格要求媒体层“保存原始元数据”，将来 HLS 不需要元数据，RTMP 转推仍需要原始格式，因此改在 FLV 封装处最合适。

## Risks

- **首帧超标**：若 P95 > 500 ms，按规格如实记录并单独立项分析，不在本变更中调优。
- **OBS 编码器**：主机上的 NVENC 与 x264 行为不同。本次固定使用 x264，保证 GOP 间隔可控。
- **测量误差**：rVFC 与 vmem 回调口径不同，两种播放器的结果不能直接比较，只分别对比 500 ms 目标。
- **桌面依赖**：OBS 和 Chrome 需要在交互式桌面运行，测量期间不要操作这些窗口。
