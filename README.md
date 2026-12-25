# StreamRelay · 高性能多协议流媒体分发与边缘回源服务器

面向 Linux 的 C++17 直播服务器，参考 SRS 和 ZLMediaKit 的核心链路。目标是一次接入 H.264/AAC 直播流，向多路 HTTP-FLV 和 HLS 观众分发，并让边缘节点按需从源站拉流。协议解析与封装全部手写，禁止调用 FFmpeg 命令行或使用外部流媒体库代替实现。

**M0–M3.2 独立里程碑全部验收归档**　Linux 主程序支持 Origin（`--rtmp` / `--role origin`）与 Edge（`--role edge --origin <host:port>`）两种部署模式：Origin 接收 RTMP 推流并经有界分级内存池（`64 MiB` 硬上限）、H.264/AAC 解帧与 GOP 缓存在同一 `--http-port` 上并行提供基于 `sendmsg` 零拷贝分散写的 HTTP-FLV（含慢读高低水位 `128 KiB / 512 KiB` 按 GOP 跳帧恢复与 `2 MiB` 硬上限/超时隔离）与手写 188 字节 MPEG-TS 内存 HLS 播放；Edge 仅监听 `--http-port`，实现按需回源、Singleflight 合并、并发上限控制、退避抖动、宽限期重入与旧代次隔离；经 M3.2 自研 `epoll` 压测工具实测，单流 1,000 路持续读流稳定出口 `1008.24 Mbps`、RSS 峰值 `13.46 MiB`、TTFF P95 `7.81 ms`，Origin-Edge 千级并发回源建连数严格为 `1`。

[基线记录](docs/baseline.md) · [开发制度](docs/development.md) · [恢复 OpenSpec](docs/development.md#恢复本地工具) · [路线图](ROADMAP.md) · [M1.5 验收报告](docs/m1.5-acceptance.md) · [M3.2 调优报告](docs/m3.2-tuning-report.md) · [进程生命周期规格](openspec/specs/server-lifecycle/spec.md) · [TCP 连接规格](openspec/specs/tcp-connections/spec.md) · [RTMP 推流规格](openspec/specs/rtmp-ingest/spec.md) · [媒体与 GOP 缓存规格](openspec/specs/media-gop-cache/spec.md) · [HTTP-FLV 播放规格](openspec/specs/http-flv-playback/spec.md) · [内存池与慢读恢复规格](openspec/specs/memory-pool-and-slow-reader/spec.md) · [HLS 播放规格](openspec/specs/hls-playback/spec.md) · [边缘回源规格](openspec/specs/edge-origin-relay/spec.md) · [容量压测规格](openspec/specs/capacity-loadtest/spec.md)

StreamRelay 独立构建和运行。下游应用边界见[架构设计](ARCHITECTURE.md#与业务应用的边界)。

## 在 Linux 下编译和运行

在项目根目录执行。WSL 可先执行 `cd /mnt/d/Projects/Applications/StreamRelay`。开发预设需要 CMake 3.21+、GNU Make、GCC 和 Python 3.8+。首次按下方说明准备 GoogleTest。

```sh
bash tools/prepare_googletest.sh
cmake --preset debug
cmake --build --preset debug --parallel 4
ctest --preset debug
./build/debug/streamrelay --rtmp --port 1935 --http-port 8080
```

等待唯一一行 `READY`，依次包含 RTMP 推流回环地址（默认端口 `1935`）和 HTTP-FLV 播放回环地址（默认端口 `8080`）。随后：

- **RTMP 推流（OBS Studio）**：选择自定义 RTMP 服务，地址指向本机回环 `1935` 端口的 `/live` 应用，推流码填 `demo`（可带查询参数如 `demo?token=xxx`，日志自动脱敏）。
- **HTTP-FLV 播放（VLC / flv.js）**：使用 HTTP 协议请求本机回环 `8080` 端口的 `/live/demo.flv`（与推流共享规范化流键 `__defaultVhost__/live/demo`；查询参数与 `.flv` 后缀不影响流键匹配）。
- **HLS 播放（VLC / Safari / hls.js）**：在同一 `8080` 端口请求 `/live/demo.m3u8`（或 `/live/demo/index.m3u8`），服务端按 2 秒目标片长在 IDR 边界切分内存 188 字节 MPEG-TS 片段（`/live/demo/<seq>.ts`，`video/mp2t`），M3U8 滑动窗口默认 5 片、淘汰宽限 3 片、单片硬上限 `8 MiB`，跨重新发布自动输出 `#EXT-X-DISCONTINUITY` 且不写 `#EXT-X-ENDLIST`。
- **支持编码**：视频 H.264（AVC），音频 AAC（含 `AudioSpecificConfig` 与裸帧）；Script Tag 自动剥离 RTMP 前导 `@setDataFrame`，直接从 `onMetaData` 输出。
- **实测客户端版本**：OBS Studio `33.0.3`（x264 CBR 2500 kbps / 720p30 / 2 s GOP / AAC 160 kbps 48 kHz）、VLC `3.0.24 Vetinari`、flv.js `1.6.2`（Chrome `159.0.8154.108`），详见 [M1.5 实机验收报告](docs/m1.5-acceptance.md)。

按 Ctrl+C 或向该进程发 SIGTERM 停止，退出码为 0。再指定刚才的端口即可重启。启动失败时检查标准错误，无需手动清理端口。

将 `debug` 换成 `release`、`asan-ubsan` 或 `tsan` 可独立复测。后两套需要 Clang 及对应运行库。只构建服务时可使用 CMake 3.16+，无需测试工具。

```sh
cmake -S . -B build/server -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build/server --parallel 4
./build/server/streamrelay --rtmp --workers 2 --port 0 --http-port 0
```

## 启动参数

支持 Origin 与 Edge 两种模式：Origin 模式需显式指定 `--rtmp` 或 `--role origin`；Edge 模式需指定 `--role edge --origin <host:port>`（仅监听 `--http-port`，不监听 RTMP 端口）。缺值、重复、越界、角色冲突或未知选项均以 `START_FAILED` 非零退出。

| 参数 | 范围 | 默认值 |
| --- | --- | --- |
| `--role` | `origin` 或 `edge`（`--rtmp` 等价于 `--role origin`） | `origin` |
| `--origin` | `<host:port>`（仅 Edge 模式必填，端口 1 至 65535） | 无 |
| `--origin-grace-ms` | 50 至 300000（Edge 无人观看宽限期毫秒） | 5000 |
| `--origin-max-concurrent` | 1 至 1024（Edge 节点最大并发回源路数） | 64 |
| `--port` | 0 至 65535，0 自动分配（Origin RTMP 推流端口） | 1935 |
| `--http-port` | 0 至 65535，0 自动分配（HTTP-FLV / HLS 播放端口） | 8080 |
| `--workers` | 1 至 32 | 2 |
| `--idle-timeout-ms` | 1 至 3600000 | 30000 |
| `--write-timeout-ms` | 1 至 3600000 | 5000 |
| `--control-port` | 1 至 65535，仅回环监听，须与 `--control-token` 同时提供 | 无（关闭媒体鉴权） |
| `--control-token` | 非空字符串，也可由 `STREAMRELAY_CONTROL_TOKEN` 提供 | 无（关闭媒体鉴权） |

启用 `--control-port` 与 `--control-token`（或仅设置环境变量配合 `--control-port`）后，RTMP 发布需携带 `publish` 票据，HTTP-FLV 与 HLS 播放列表/分片需携带 `watch` 票据；票据通过 URL 查询参数 `?token=...` 传递，不参与流键规范化。控制接口仅监听 `127.0.0.1:<control-port>`，所有请求需带 `X-Control-Token`，绑定失败时进程以非零状态退出。控制面接口与错误语义见[媒体访问控制规格](openspec/specs/media-access-control/spec.md)。

```sh
./build/debug/streamrelay --rtmp --port 1935 --http-port 8080 \
  --control-port 1985 --control-token ctl-secret
# 登记票据（expires_at_ms 为 Unix epoch 毫秒）
curl -X POST -H 'X-Control-Token: ctl-secret' \
  --data-urlencode 'token=<opaque-ticket>' \
  --data-urlencode 'stream_key=__defaultVhost__/live/demo' \
  --data-urlencode 'purpose=publish' \
  --data-urlencode "expires_at_ms=$(( $(date +%s%3N) + 900000 ))" \
  http://127.0.0.1:1985/control/v1/grants
# 查询真实流状态（publishing / generation / ready / subscribers）
curl -H 'X-Control-Token: ctl-secret' \
  --get --data-urlencode 'stream_key=__defaultVhost__/live/demo' \
  http://127.0.0.1:1985/control/v1/streams
# 撤销票据并关闭其活动连接
curl -X POST -H 'X-Control-Token: ctl-secret' \
  --data-urlencode 'token=<opaque-ticket>' \
  http://127.0.0.1:1985/control/v1/grants/revoke
```

未配置控制参数时，发布与播放入口保持原有开放行为，控制接口不监听。票据不持久化，重启后需重新登记。

控制请求头（含末尾空行）最多 8 KiB，正文最多 4 KiB。畸形字段、重复参数或超限请求返回 `400`；已知端点使用错误方法返回 `405`。撤销响应中的 `closed` 是成功投递的关闭任务数，不是已确认断开的连接数。Worker 普通任务队列满时仍会请求独立关闭，需通过对端断开及流状态判断结果。

### 当前部署与验证边界

- RTMP 与 HTTP 媒体端口目前也只监听 `127.0.0.1`，尚无监听地址参数；已有独立验收与压测使用同机 / WSL 回环，不能视作跨物理机部署验收。控制接口保持回环限制。
- 媒体鉴权验证覆盖单 Origin。Edge 的 HTTP-FLV 回源请求目前不携带票据，不能直接从开启鉴权的 Origin 拉流；鉴权节点间回源尚未实现，不能把无鉴权 Origin–Edge 的验证结果外推到该组合。
- 鉴权回归结果、逐场景覆盖、历史 LiveMesh 联调证据与验收范围见[媒体鉴权补充验证记录](docs/media-access-control-verification.md)。该变更已于 2026-12-25 验收；验收记录不包含部署或推送授权。
- M3.2 的千级指标来自无鉴权 HTTP-FLV、回环网络和 15–20 秒稳态窗口；TTFF 测量的是收到首个视频 IDR，不是播放器送显。详见[测量口径](docs/m3.2-tuning-report.md#3-负载模型与复现命令)。

## 对端错误与断流行为

| 场景 | 对端实际看到的结果 |
| --- | --- |
| 重复同流键推流 | 第二路收到 `NetStream.Publish.BadName` 并断开，原发布者不受影响 |
| 请求不存在的流（无活跃发布者） | HTTP `404 Not Found` 并关闭连接 |
| 冷流等待超时（发布中但无配置/IDR） | 非阻塞等待最长 5 秒后返回 HTTP `504 Gateway Timeout` 并关闭连接 |
| 非法请求 / 路径穿越 / 超长头 | HTTP `400 Bad Request`（非 GET/OPTIONS 返回 `405 Method Not Allowed`）并关闭连接 |
| CORS 预检 `OPTIONS` | HTTP `204 No Content`（含 `Access-Control-Allow-Origin: *`） |
| 推流正常结束 | 观众收到 HTTP Chunked 终止块 `0\r\n\r\n` 后干净关闭（实测 VLC 触发 `EndReached`，flv.js 触发 `LOADING_COMPLETE`/`ended`） |
| 开启鉴权后无票据/错票据/错用途/错流键/过期票据 | RTMP 收到 `NetStream.Publish.Unauthorized`，HTTP-FLV / HLS 播放列表与分片返回 `403 Forbidden` 并关闭连接 |
| 撤销活动票据 | 对应发布或观看连接被关闭；发布撤销释放流键并结束订阅，观看撤销仅影响该票据的连接 |
| 观众停读（慢连接） | 队列超过高水位 `512 KiB` 时保留已部分写出的队头并丢弃待发旧帧，等待队列回落至低水位 `128 KiB` 且新 IDR 到达后自动重发最新 Sequence Header 恢复；超过 `2 MiB` 硬上限、`write-timeout-ms` 或等待 IDR 超 `10 s` 时仅断开该观众并归零内存池占用，发布者与正常观众不受影响 |

### 正常停机与资源上限

收到 SIGINT 或 SIGTERM 后停止接入和读取，只发送已经进入待发队列的内容。标准错误显示 `DRAINING`。所有工作线程共用首次停机起算的 2 秒期限，队列空即提前关闭。到期仍无法发送时报告 `drain_timeout`，放弃余量并正常退出。重复信号不会延长等待。

媒体接入上限为 4096 条，含待交接连接（独立控制接口不占用媒体连接槽位）。每个工作线程待交接连接最多 64 条、跨线程定向出站任务最多 8192 项、连接工作任务最多 32768 项。媒体负载由全局有界分级内存池分配（`2 KiB` / `16 KiB` / `64 KiB` / `256 KiB` 四档，总硬上限 `64 MiB`），HTTP-FLV 多观众通过 `sendmsg` 零拷贝共享只读负载。RTMP 连接输出上限 256 KiB，HTTP-FLV 播放连接慢读高低水位 `128 KiB / 512 KiB`、硬上限 `2 MiB`、IDR 等待上限 `10 s`；HTTP 请求头上限 8 KiB。RTMP 协议层入站 Chunk Size 上限 65536 字节（服务端出站 4096 字节），单条控制/AMF0 消息上限 64 KiB，单条音视频消息上限 2 MiB，AMF0 最大嵌套深度 16，单连接活跃 `csid` 上限 64。

## 准备单元测试环境

在 Linux 运行 `bash tools/prepare_googletest.sh`。脚本首次通过 curl 下载 GoogleTest 1.17.0 源码，用 SHA-256 核对后本地编译，安装到 `.cache/googletest-1.17.0/`。再次运行复用已校验的压缩包。无需安装到系统目录。该步骤需要 Bash、curl、tar、sha256sum、CMake 和 C++17 工具链。

预设通过 `GTest_ROOT` 提供安装位置。CTest 注册 `network_tests`（M1.1 底层网络与回显桩回归）、`rtmp_tests`（M1.2 RTMP 协议与并发单元测试）、`media_tests`（M1.3 H.264/AAC 解包、GOP 缓存与中途订阅测试）、`flv_tests`（M1.4 FLV 封装、HTTP 解析与非阻塞冷流等待测试）、`pool_slow_reader_tests`（M2.1 有界内存池、分散写零拷贝与慢观众 GOP 跳帧恢复测试）、`hls_tests`（M2.2 Annex B/ADTS、188 字节 TS/CRC32/PCR、滑动 M3U8 与统一路由测试）、`edge_relay_tests`（M3.1 HTTP-FLV 客户端解封装、并发请求合并、退避抖动、宽限期重入、HLS 租约与旧代次隔离测试）、`access_control_tests`（票据校验、撤销、过期与控制接口单元测试）、`process_lifecycle` 和 `access_process_lifecycle`（Python 黑盒进程测试，可分别通过 `python3 tests/process_test.py ./build/debug/streamrelay -v` 与 `python3 tests/access_process_test.py ./build/debug/streamrelay -v` 单独执行）。

## 目录与能力

| 模块 | 当前职责或计划 |
| --- | --- |
| `src/main.cpp`、`src/net/` | 启动参数（Origin/Edge）、信号、单/双监听主从 Reactor、非阻塞连接、`sendmsg` 分散写队列、跨线程代次安全投递与限时停机 |
| `src/access/` | 可选媒体鉴权票据存储、连接登记、主动断流与回环控制接口 |
| `src/protocol/rtmp/` | 已实现简单握手、Chunk/扩展时间戳、AMF0、推流信令、规范化流键与单发布者互斥 |
| `src/media/` | 已实现统一只读 MediaPacket、有界分级内存池、H.264/AAC 解包、有界 GOP 缓存、热流中途订阅、非阻塞冷流等待与慢读高低水位/GOP 跳帧恢复 |
| `src/protocol/flv/` | 已实现 HTTP/1.1 Chunked 封装与客户端解封装、零拷贝 FLV Tag/PreviousTagSize 分散写、统一 HTTP 播放路由与慢读恢复/硬上限隔离 |
| `src/protocol/hls/` | 已实现手写 Annex B/ADTS、188 字节 MPEG-TS（PAT/PMT/CRC32/PES/PCR）、内存切片与滑动 M3U8 |
| `src/cluster/` | 已实现 Origin/Edge 按需回源状态机、并发请求合并、退避抖动、宽限期重入、HLS 租约续期与旧代次隔离 |
| `tools/` | 独立 C++17 `epoll` 压测工具（`streamrelay_loadtest`）、M3.2 编排与 `/proc` 采样脚本（`run_m32_bench.py`）、M1.5 实机探针与 GoogleTest 准备脚本 |

## 容量压测与调优（M3.2）

构建 Release 服务端与独立压测工具后，可一键复现单流 1,000 路、10 流分散、5% 慢读混合及 Origin-Edge 1,000 路回源四组场景（完整环境、瓶颈与优化前后对比见 [M3.2 调优报告](docs/m3.2-tuning-report.md)）：

```sh
cmake -S . -B build/server -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build/server --parallel 4
python3 tools/run_m32_bench.py \
  --server ./build/server/streamrelay \
  --loadtest ./build/server/streamrelay_loadtest \
  --workers 4 --viewers 1000 --bitrate-kbps 1000 --connect-rate 250 --duration-sec 20 \
  --json-out build/server/m32_optimized.json
```
