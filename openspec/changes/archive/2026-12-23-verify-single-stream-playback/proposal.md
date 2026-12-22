# Proposal

**StreamRelay M1.5 · 真实单路独立验收**　Archived（2026-12-23 开发者确认带已知缺口放行验收；基于[已归档的 M1.4](../archive/2026-12-22-add-http-flv-playback/tasks.md#验证记录) `744ef06`）。

## Why

M1.1 至 M1.4 已用字节样本和自研 TCP 客户端完成 RTMP 接入、GOP 缓存和 HTTP-FLV 出口的自动化验证，但还没有用真实 OBS、VLC 与 flv.js 跑通单路直播，也没有首帧耗时基线。[路线图 M1.5](../../../ROADMAP.md#m15-真实单路独立验收) 要求在进入 M2 优化前完成这一关，避免后续工作建立在未经真实播放器检验的协议细节上。

2026-12-22 冒烟检查（Windows FFmpeg 测试源推流，curl 拉流，ffprobe 分析）已发现一处互操作缺陷：HTTP-FLV 输出的首个 Script Tag 原样保留 RTMP 的 `@setDataFrame` 前缀（`02 00 0D "@setDataFrame" 02 00 0A "onMetaData" ...`），ffprobe 将其识别为未知数据流（`codec_type=data`，`Unsupported codec with id 0`）。FLV 文件格式要求脚本 Tag 直接以 `onMetaData` 开头，SRS 等实现会在输出前剥离该前缀。

## What Changes

- **缺陷修复（`src/protocol/flv/`）**：FLV 封装器在写 Script Tag 时，若负载以 AMF0 字符串 `@setDataFrame` 开头则跳过这 16 字节，从 `onMetaData` 开始输出。媒体层仍按[现行规格](../../specs/media-gop-cache/spec.md)保存原始元数据，不改 RTMP 与 GOP 缓存行为。
- **验收工具（`tools/`，不被服务端运行时依赖）**：
  - `prepare_players.ps1`：下载固定版本的 VLC 便携包与 flv.js 发行包到 `.cache/players/` 并校验哈希。
  - `m15_assets.py`：用 Python 标准库生成可辨认的 A/B 两段测试音（440 Hz / 880 Hz WAV）。
  - `obs_control.mjs`：经 OBS 内置 obs-websocket v5 创建专用配置文件与场景集合（不改动现有“未命名”配置），控制场景 A（红底、文字 A、440 Hz）与场景 B（蓝底、文字 B、880 Hz）、推流开始和停止。
  - `flvjs_probe.html` 与 `m15_web_server.mjs`：本地静态页按参数循环播放并采集首帧、连续播放、重连与画面颜色/音调识别结果，写入 `test-results/m15/`。
  - `vlc_probe.py`：用 ctypes 直接调用便携 VLC 的 libvlc，通过视频显示回调与音频回调测量首帧显示时刻、帧间隔、画面颜色和主频。
  - `m15_report.py`：汇总 JSONL 结果，输出首帧分布（P50/P95/最大值）、失败次数及各场景判定。
- **验收报告与文档**：新增 `docs/m1.5-acceptance.md` 记录环境、版本、参数、测量口径、结果和未验证项。更新 README 的实测版本与对端行为说明。路线图勾选留到开发者验收后。

## Non-Goals

- 不做 M2.1 内存池与跳帧恢复、M2.2 HLS、M3 回源与压测。
- 不改监听地址。服务仍只绑定 `127.0.0.1`，本次在同一台 Windows 主机经 WSL2 mirrored 网络回环验证，不做跨机局域网测试（见 design 决策 1）。
- 不启动或依赖 LiveMesh，不做联合验收。
- 不调优首帧。若 P95 超标，记录分布与原因，另行立项。

## Capabilities

- **New** `single-stream-acceptance`：真实客户端单路互通与首帧基线的验收场景。
- **Modified** `http-flv-playback`：新增 Script Tag 规范化要求。

## External Dependencies

| 依赖 | 用途 | 现状 |
| --- | --- | --- |
| OBS Studio 33.0.3 | 推流端 | 已安装于 `D:\Apps\obs-studio`，需启用 obs-websocket（端口 4455，已有密码） |
| VLC 3.0.x（便携 zip） | 播放端 1 | 未安装，由脚本下载到 `.cache/players/`，不写系统目录 |
| flv.js 1.6.2 | 播放端 2 | 由脚本从 npm 注册表下载到 `.cache/players/` |
| Chrome 159 | flv.js 宿主 | 已安装 |
| WSL2 Ubuntu 24.04（mirrored） | 运行服务 | 已就绪，`debug` 43/43 通过 |

无公开协议、地址格式或启动参数变化，无下游迁移事项。Script Tag 修复使输出更符合 FLV 规范，对已有播放器只减少无效数据。
