# Design: M3.2 持续收流容量压测工具与调优方案

## Context

`streamrelay` 在 M3.1 已具备单节点 Origin（RTMP 推流 + HTTP-FLV/HLS 播放）与 Origin-Edge 双节点按需回源能力。M3.2 需要验证 1 路推流下至少 1,000 路实际持续读流的承载能力。若采用单线程脚本语言（如 Python `asyncio`）模拟 1,000 路持续收流，在 1 Gbps+ 回环吞吐下压测端自身会先于服务端成为 CPU 瓶颈，导致测得的服务端吞吐、首帧延迟与 CPU 占用失真。

## Decisions

### 1. 双层工具架构：C++17 `epoll` 压测引擎 + Python 编排采样器
- **`tools/loadtest.cpp`（编译为独立可执行文件 `streamrelay_loadtest`）**：
  - 仅依赖 POSIX socket、`epoll` 与 `Threads::Threads`，不依赖服务端运行时库，也不被 `streamrelay` 依赖。
  - **内置合成 RTMP 推流器**：支持 `--streams N` 路并发推流（流键 `/live/bench_0` .. `/live/bench_{N-1}`）。执行标准 RTMP 握手与 `connect` / `createStream` / `publish`，按目标 `--bitrate-kbps`、`--fps` 与 `--gop-sec` 定时发送有效的 AVC Sequence Header（SPS/PPS）、AAC AudioSpecificConfig、周期性 IDR 关键帧、P 帧与 AAC 帧，保证服务端 `MediaDemuxer` 与 `GopCache` 正常建缓存并向观众分发真实可解码载荷。
  - **多线程 `epoll` HTTP-FLV 压测客户端**：由 `--reader-threads`（默认 4）个 `epoll` 工作线程分担 `--viewers` 路并发连接；按 `--connect-rate`（连接/秒）令牌桶平滑爬坡，避免瞬时 SYN 洪泛淹没内核队列；每连接增量解析 HTTP 状态行、Chunked 长度行、9 字节 FLV Header 与 11 字节 FLV Tag Header，记录：
    - `ttfb_ms`：从发起连接到收到 `HTTP/1.1 200` 响应头完成的耗时；
    - `ttff_ms`：从发起连接到收到首个有效视频 IDR 关键帧 FLV Tag（`tag_type == 9` 且 `frame_type == 1 && avc_packet_type == 1`）的耗时；
    - 持续字节数与断连原因（`connect_error` / `http_non_200` / `protocol_error` / `eof_early` / `read_error` / `slow_evicted`）。
  - **真实 TCP 背压慢读模拟**：按 `--slow-ratio` 将部分连接标记为慢读者，为其设置每秒读取字节配额（`--slow-rate-kbps * 1000 / 8`）。当某慢连接在当前 100 ms 时间片内消耗完配额时，从 `epoll` 暂时摘除 `EPOLLIN` 并在下一时间片恢复监听，从而制造真实内核接收缓冲积压与服务端写背压，完整触发服务端的 M2.1 慢读跳帧或硬上限断开逻辑。
- **`tools/run_m32_bench.py`（Python 3 标准库编排脚本）**：
  - 启动前核算并打印理论出口带宽：`viewers * bitrate_kbps / 1000.0` Mbps（及 MB/s）。
  - 采集并记录环境元数据：CPU 型号/核数、总内存、内核版本（`uname -r`）、`ulimit -n`、`net.core.somaxconn`、编译器与构建参数。
  - 托管 `streamrelay`（支持单 Origin 与 Origin+Edge 双进程），通过 `/proc/<pid>/stat`（utime+stime 差分换算 CPU%）与 `/proc/<pid>/status`（`VmRSS`）及 `/proc/<pid>/fd` 计数每秒采样，汇总均值与峰值。
  - 在 Edge-Origin 场景中解析 Edge 进程标准输出中的 `EDGE_RELAY_START` / `EDGE_RELAY_STOP` 日志，核对回源建连总数。
  - 输出 JSON 结果文件与 Markdown 摘要表，直接支撑 `docs/m3.2-tuning-report.md` 复现。

### 2. 负载模型与默认压测矩阵
为兼顾本机 WSL2/Linux 回环带宽与千级并发验证目标，定义四组标准场景：
1. **单流千级并发（核心验收）**：`--streams 1 --viewers 1000 --bitrate-kbps 1000 --fps 30 --gop-sec 2 --connect-rate 250 --duration-sec 20`（理论出口带宽 `1,000 Mbps ≈ 125 MB/s`）。
2. **多流分散**：`--streams 10 --viewers 1000 --bitrate-kbps 1000 --connect-rate 250 --duration-sec 15`（每流 100 观众，验证多流哈希、并发发布与分发隔离）。
3. **慢读混合**：`--streams 1 --viewers 1000 --bitrate-kbps 1000 --slow-ratio 0.05 --slow-rate-kbps 64 --connect-rate 250 --duration-sec 20`（950 正常观众 + 50 限速 64 kbps 慢读者，验证正常观众零受扰与慢读隔离）。
4. **Origin-Edge 千级并发回源**：1 路推流到 Origin，Edge 侧承载 `--viewers 1000 --bitrate-kbps 1000 --connect-rate 250 --duration-sec 20`，验证 Edge 稳定服务 1,000 路观众且回源建连数严格为 `1`。

### 3. 瓶颈定位与服务端调优策略
- 遵循"先测量、后优化、再复测"原则：先在未改动服务端代码的前提下运行上述基线压测并留存数据。
- 重点检查以下常见千级并发热点：
  1. `listen()` backlog 与 `SO_REUSEADDR` / `TCP_NODELAY`；
  2. `StreamHub` 分发路径锁粒度（持锁遍历 1,000 个订阅者 vs. 快照/按 Worker 分桶批量投递）；
  3. Worker `epoll_wait` 事件数组容量与单次 `wake` 批量分发开销；
  4. `PayloadPool` 在高并发释放/借用时的锁竞争与块档位命中率；
  5. 高并发下每连接 `HttpFlvSession` 状态内存占用（RSS 控制）。
- 每项服务端优化必须保持代码简洁、边界清晰，且通过全部 4 套预设（`debug` / `release` / `asan-ubsan` / `tsan`）单元测试与 `process_test.py` 回归。

## Alternatives Considered

- **使用 Python `asyncio` 编写压测客户端**：开发快但在 1,000 连接 × 1 Mbps（125 MB/s）连续 Chunked + FLV 解析下，单核 Python 事件循环极易跑满 100% CPU，导致测出的延迟和吞吐反映的是客户端瓶颈而非 `streamrelay`。因此选用 C++17 多线程 `epoll` 压测引擎，Python 仅做进程编排与 `/proc` 采样。
- **使用外部工具（FFmpeg 推流 + wrk/ab 拉流）**：违反仓库禁止依赖 FFmpeg 的约束，且通用 HTTP 压测工具无法理解 FLV 长连接与首帧 IDR 统计口径，也无法精确模拟慢读 TCP 背压。

## Risks & Mitigations

- **Linux / WSL2 文件描述符上限（`ulimit -n`）不足**：千级并发在同一主机上同时运行服务端（1,000+ FD）与压测端（1,000+ FD）需要至少 `ulimit -n >= 4096`。编排脚本将在启动前自动检测 `RLIMIT_NOFILE` 并给出明确提示或尝试在允许范围内提升软限制（`setrlimit`）。
- **短暂端口耗尽（`ip_local_port_range` / `TIME_WAIT`）**：单次 1,000 连接远低于常见 28,000+ 临时端口池，但在连续多轮压测间预留短暂冷却或启用不同监听端口可避免端口冲突。
- **CI/CTest 运行时长**：CTest 自动化测试（`tests/loadtest_test.py`）使用小规模快速参数（如 `viewers=20~40`、`duration=2~3s`），控制在 15 秒内完成；1,000 路全量压测作为独立命令在 Release 构建下运行并记录到调优报告。
