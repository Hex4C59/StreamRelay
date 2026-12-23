# Tasks: M3.2 持续收流容量压测工具与调优报告

Status: Ready for Acceptance

## 1. 压测引擎与参数校验（AC-01 ~ AC-04）

- [x] 1.1（红灯）编写 `tests/loadtest_test.py` 覆盖 AC-01 参数校验/带宽核算、AC-02 单流多观众、AC-03 多流分散与 AC-04 慢读混合隔离，确认缺失 `streamrelay_loadtest` 时按预期失败。
- [x] 1.2（绿灯）实现 `tools/loadtest.cpp`（合成 RTMP 推流器、多线程 `epoll` HTTP-FLV 压测客户端、真实 TCP 背压慢读限速与 JSON 指标统计）并在 `CMakeLists.txt` 注册 `streamrelay_loadtest` 与 `loadtest_smoke` CTest 用例。
- [x] 1.3（重构回归）在四套预设下验证 `loadtest_smoke` 与既有 69 项单元/9 项进程测试全绿，确认 `streamrelay` 不依赖 `tools/`。

## 2. 压测编排器与千级并发基线实测（AC-05, AC-06）

- [x] 2.1 实现 `tools/run_m32_bench.py`（环境采集、出口带宽核算、`/proc/<pid>` CPU/RSS/FD 采样、Origin 单节点与 Origin-Edge 双进程编排、回源建连计数与报告数据导出）。
- [x] 2.2 在 Linux Release 构建下运行基线千级并发压测（单流 1,000 观众、10 流分散 1,000 观众、慢读混合 1,000 观众、Origin-Edge 1,000 观众）并保存基线数据（`build/server/m32_baseline.json`）。

## 3. 瓶颈定位、针对性调优与复测（AC-07）

- [x] 3.1 分析基线实测数据定位瓶颈（`kCapacity=256` 硬上限、`Inbox` 队列上限与 32 KiB `closing` 拷贝、`WorkerDispatch` 冗余 `eventfd_write` 唤醒、`Connections` `std::map` 查找与 `TCP_NODELAY`），实施最小化服务端优化。
- [x] 3.2 复跑四套 CMake 预设（`debug`、`release`、`asan-ubsan`、`tsan`）全量测试与 `build/server` 进程测试，确认 100% 通过且零警告/零 Sanitizer 问题。
- [x] 3.3 以完全相同的负载模型与命令复跑千级并发压测，收集优化后数据（`build/server/m32_optimized.json`）。

## 4. 调优报告与文档更新（AC-08）

- [x] 4.1 编写 `docs/m3.2-tuning-report.md`，记录硬件、内核、出口带宽核算、构建与编码参数、负载模型、复现命令、瓶颈分析、优化前后对比结果以及与 LiveMesh M4 联测的指标口径。
- [x] 4.2 更新 `README.md` 补充压测工具构建与使用说明，运行 `openspec validate add-capacity-loadtest-and-tuning --strict` 校验通过。

## 验证记录

### 1. 四套 CMake Preset 与独立 Server 全量回归（2026-12-23，WSL2 Linux 6.18.33.2）
- `debug`（g++）：**70/70 PASSED**（14.17s，含 `loadtest_smoke` 8.34s），零新增告警。
- `release`（g++）：**70/70 PASSED**（14.08s，含 `loadtest_smoke` 8.33s），零新增告警。
- `asan-ubsan`（clang++）：**70/70 PASSED**（17.79s，含 `loadtest_smoke` 8.71s），零 ASan/UBSan 问题。
- `tsan`（clang++）：**70/70 PASSED**（17.17s，含 `loadtest_smoke` 8.70s），零 TSan 数据竞争。
- `build/server`（Release，`BUILD_TESTING=OFF`）+ `python3 tests/process_test.py ./build/server/streamrelay -v`：**9/9 PASSED**（4.457s）。

### 2. 千级并发基线 vs 优化后实测结果（Release，`--workers 4`，`1000 kbps`，`--connect-rate 250`）
- `single_1000`：稳定连接 `255 → 1000/1000`，吞吐 `257.10 → 1008.24 Mbps`，TTFF P50/P95/P99 `0.78/13.78/20.62 → 0.70/7.81/19.68 ms`，RSS 峰值 `13.46 MiB`，早断 `745 → 0`。
- `multi_stream`（10 流）：稳定连接 `246 → 1000/1000`，吞吐 `248.03 → 1008.24 Mbps`，TTFF P50/P95/P99 `0.74/16.19/25.26 → 0.75/12.05/31.90 ms`，RSS 峰值 `51.54 MiB`，早断 `754 → 0`。
- `slow_mix`（5% 慢读 64 kbps）：稳定连接 `255 → 1000/1000`，吞吐 `209.89 → 961.03 Mbps`（正常观众 `957.83 Mbps`），TTFF P50/P95/P99 `0.70/16.24/28.92 → 0.72/6.87/16.08 ms`，正常观众早断 `745 → 0`。
- `edge_origin_1000`：Edge 稳定连接 `256 → 1000/1000`，吞吐 `258.11 → 1008.24 Mbps`，TTFF P50/P95/P99 `0.77/10.42/18.46 → 0.71/9.72/16.65 ms`，Edge RSS 峰值 `13.51 MiB`，Origin CPU 均值 `0.45%`，上游回源建连数 `EDGE_RELAY_START = 1`（早断 `0`）。
- 完整报告：`docs/m3.2-tuning-report.md`。
