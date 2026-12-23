# capacity-loadtest Specification

## Purpose

定义 StreamRelay 持续收流容量压测工具（`tools/loadtest.cpp` 与 `tools/run_m32_bench.py`）的参数校验与理论出口带宽核算、单流多观众/多流分散/慢读混合/Origin-Edge 千级并发压测统计口径、瓶颈调优与全预设回归验证，以及可复现调优报告（`docs/m3.2-tuning-report.md`）的交付契约。

## Requirements

### Requirement: 压测工具参数控制与理论带宽核算

`tools/` 下的压测工具（`streamrelay_loadtest` 与 `tools/run_m32_bench.py`）SHALL 支持通过命令行精确控制并发观众数、推流路数、建连速率、目标码率、慢读比例与限速、以及稳态运行时长，并在启动前核算理论出口带宽；任何非法或越界参数 MUST 给出明确错误并以非零状态退出。

#### Scenario: AC-01 合法参数核算理论带宽且非法参数 Fail-Fast
- **GIVEN** 编译完成的 `streamrelay_loadtest` 可执行文件
- **WHEN** 传入合法参数（如 `--streams 1 --viewers 1000 --bitrate-kbps 1000 --connect-rate 250 --duration-sec 20`）或非法参数（如 `--viewers 0`、`--slow-ratio 1.5`、`--connect-rate 0`、未知选项）
- **THEN** 合法调用在压测结果中明确输出理论出口带宽（`viewers * bitrate_kbps / 1000.0` Mbps）及全部配置参数
- **AND** 非法调用在标准错误输出原因并以非零状态退出，不发起网络连接

### Requirement: 多场景持续收流压测与统计口径

压测工具 SHALL 内置合成 RTMP 推流器与多线程 `epoll` HTTP-FLV 压测客户端，支持单流多观众、多流分散及慢读混合三种核心负载模型，并在稳态窗口内持续校验 HTTP-FLV 协议头与视频关键帧，输出可机读的 JSON 指标报告。

#### Scenario: AC-02 单流多观众持续收流与延迟吞吐统计
- **GIVEN** 运行中的 `streamrelay` Origin 实例
- **WHEN** 启动 `streamrelay_loadtest` 以单流多观众模式（控制 `--connect-rate` 与 `--duration-sec`）推流并持续拉流
- **THEN** 压测工具输出包含理论带宽、实测持续吞吐（Mbps）、目标/峰值/稳态连接数、首字节（TTFB）与首帧（首个视频 IDR Tag，TTFF）的 P50/P95/P99 延迟，以及按原因分类的断连计数
- **AND** 正常观众均收到有效 FLV Header 与视频 IDR 帧且稳态持续收流

#### Scenario: AC-03 多流分散压测无串流冲突
- **GIVEN** 运行中的 `streamrelay` Origin 实例
- **WHEN** 启动 `streamrelay_loadtest` 以 `--streams N`（`N >= 4`）将观众均匀分散至多路独立流
- **THEN** 全部 `N` 路推流均成功建立，每路流上的观众均收到对应流的有效数据并持续读流，稳态连接数达到目标值且无异常断连

#### Scenario: AC-04 慢读混合压测与正常观众隔离
- **GIVEN** 运行中的 `streamrelay` Origin 实例
- **WHEN** 启动 `streamrelay_loadtest` 以 `--slow-ratio > 0` 与低速 `--slow-rate-kbps` 注入真实 TCP 背压慢读者，同时保留正常速度观众持续收流
- **THEN** 正常观众保持持续收流且零异常断连，实测吞吐与目标码率匹配
- **AND** 慢读者按服务端慢读策略被限速降帧或断开，且断连统计准确区分慢读者与正常观众

### Requirement: 千级并发持续收流与 Edge-Origin 回源收敛验证

在 Linux Release 构建下，压测编排工具 SHALL 能够驱动至少 1,000 路实际持续读流并采集服务端 CPU、RSS 与 FD 指标，覆盖单节点 Origin 与 Origin-Edge 双节点拓扑。

#### Scenario: AC-05 单流千级并发持续读流实测
- **GIVEN** Release 模式构建的 `streamrelay` Origin 实例（`--role origin`）与足够的进程文件描述符上限
- **WHEN** 通过 `tools/run_m32_bench.py` 运行 1 路推流、至少 1,000 路持续 HTTP-FLV 读流的稳态压测
- **THEN** 报告先列出理论出口带宽核算，且实测达成至少 1,000 路稳定持续读流
- **AND** 完整记录实测吞吐、服务端 CPU%、RSS、FD 峰值、首帧 P50/P95/P99 与断连原因明细

#### Scenario: AC-06 Origin-Edge 千级并发回源收敛实测
- **GIVEN** Release 模式构建的 Origin 与 Edge 双进程实例（Edge 通过 `--role edge --origin` 回源）
- **WHEN** 向 Origin 推 1 路流，通过 `tools/run_m32_bench.py` 向 Edge 发起至少 1,000 路持续 HTTP-FLV 读流
- **THEN** Edge 侧达成至少 1,000 路稳定持续读流
- **AND** 统计到的上游回源建连数严格为 `1`（无并发重复建连或回源风暴）

### Requirement: 瓶颈定位、针对性调优与可复现报告

基于千级并发基线数据，项目 SHALL 识别真实性能瓶颈、在全量回归测试保护下完成针对性优化与同负载复测，并沉淀可复现的调优报告。

#### Scenario: AC-07 瓶颈分析、优化实施与全预设回归
- **GIVEN** 千级并发基线压测数据与服务端性能剖面
- **WHEN** 针对已识别的热点瓶颈实施服务端优化，并复跑四套预设（`debug`、`release`、`asan-ubsan`、`tsan`）单元测试、进程集成测试及相同负载的千级并发压测
- **THEN** 四套预设全部单元测试与进程测试 100% 通过，无新增编译警告或 Sanitizer 报错
- **AND** 相同负载下的优化后压测数据可与基线数据直接横向对比

#### Scenario: AC-08 可复现调优报告与文档更新
- **GIVEN** 基线与优化后的完整实测数据
- **WHEN** 编写 `docs/m3.2-tuning-report.md` 并更新 `README.md`
- **THEN** 报告完整列出硬件、内核、带宽核算、构建参数、合成编码参数、负载模型、复现命令、瓶颈分析、优化前后结果（含稳定连接数、吞吐、CPU、RSS、首帧 P50/P95/P99、断连原因、回源连接数），以及与 LiveMesh M4 联测的指标记录口径
- **AND** `README.md` 提供清晰的压测工具构建与运行命令索引
