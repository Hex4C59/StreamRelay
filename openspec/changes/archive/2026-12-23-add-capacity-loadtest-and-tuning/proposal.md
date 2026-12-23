# Change: M3.2 持续收流容量压测工具与调优报告

## Why

M1 至 M3.1 已完成 RTMP 推流、H.264/AAC 解帧与 GOP 缓存、有界内存池与慢读恢复、HTTP-FLV / HLS 统一播放以及 Origin / Edge 按需回源，但目前仓库尚无能够驱动千级并发持续读流的压测工具，也缺乏在真实高并发负载下的吞吐、延迟、资源占用与瓶颈调优基线。根据路线图 M3.2 要求，需要在 `tools/` 实现可控并发、建连速率、消费速度与运行时长的压测工具，覆盖单流多观众、多流分散、慢读混合与 Origin-Edge 回源场景，并基于实测数据定位瓶颈、实施调优并输出可复现的调优报告。

## What Changes

- **独立 C++17 `epoll` 压测工具（`tools/loadtest.cpp` → CMake 目标 `streamrelay_loadtest`）**：
  - 内置合成 RTMP 推流器，按可配置码率（`--bitrate-kbps`）、帧率（`--fps`）与 GOP 间隔（`--gop-sec`）持续推送有效 H.264/AAC 字节流，无需依赖 OBS 或 FFmpeg。
  - 内置多线程 `epoll` 非阻塞 HTTP-FLV 压测客户端，支持控制总并发数（`--viewers`）、流数量（`--streams`）、建连爬坡速率（`--connect-rate`）、稳态持续时长（`--duration-sec`）以及慢读者比例与限速（`--slow-ratio` / `--slow-rate-kbps`）。
  - 实时校验 HTTP 200、Chunked 编码、FLV Header 与完整视频 IDR Tag，统计理论出口带宽、实测持续吞吐、稳定连接数、首字节（TTFB）与首帧（TTFF）P50/P95/P99 延迟、以及断连原因分类，并输出结构化 JSON。
- **压测编排与资源采样脚本（`tools/run_m32_bench.py`）**：
  - 自动采集硬件、Linux 内核、`ulimit -n`、构建参数与理论出口带宽核算结果。
  - 托管 `streamrelay`（支持单节点 Origin 与 Origin+Edge 双进程），每秒通过 `/proc/<pid>` 采样服务端 CPU%、RSS 与打开 FD 数，结合压测工具 JSON 与 Edge 回源日志（`EDGE_RELAY_START` / `EDGE_RELAY_STOP`）生成统一报告数据。
- **服务端基线剖析与针对性调优**：
  - 在 Release 构建下完成千级并发基线压测，针对实测暴露的瓶颈（如连接队列、锁竞争、事件循环批量、发包路径或内存池争用等）实施最小化、可验证的服务端优化，并在四套预设（`debug` / `release` / `asan-ubsan` / `tsan`）全绿前提下复测对比。
- **自动化回归测试与调优报告**：
  - 新增快速压测自动化测试（纳入 CTest，验证参数校验、单流多观众、多流分散、慢读隔离与统计输出）。
  - 输出可复现调优报告 `docs/m3.2-tuning-report.md`，并更新 `README.md` 中的压测命令与指标说明。

## Non-Goals

- 不引入 FFmpeg、libav* 或第三方网络/压测框架（如 wrk/k6/libuv）；压测工具同样保持纯 C++17 Linux `epoll` + 标准 Python 3 实现。
- 不在本里程碑实施 LiveMesh M4 真实双项目联测（仅在调优报告中按路线图预留联测指标口径与记录表结构）。
- 不改变既有 RTMP / HTTP-FLV / HLS / Edge-Origin 公开协议契约；任何服务端优化不得破坏 M1.1–M3.1 已归档规格。
- 不将 `tools/` 代码反向链接进 `streamrelay` 主程序（严格遵守 `AGENTS.md` 目录依赖约束）。

## Impact

- Affected specs: 新增 `capacity-loadtest` 能力规范。
- Affected code:
  - 新增 `tools/loadtest.cpp`、`tools/run_m32_bench.py`、`tests/loadtest_test.py`、`docs/m3.2-tuning-report.md`。
  - 修改 `CMakeLists.txt`（新增独立 `streamrelay_loadtest` 目标与 CTest 用例）、`README.md`（补充 M3.2 压测工具与报告索引）。
  - 按基线瓶颈分析结果最小化调整 `src/` 中热点路径（如有，须经全部 69+ 单元与 9+ 进程测试回归）。
- External dependencies: 无新增外部依赖（仅复用 Linux `epoll`、C++17 标准库、POSIX 线程与 Python 3.8+ 标准库）。
