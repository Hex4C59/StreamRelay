# Tasks

实施时逐项记录测试名、命令、失败原因和结果。每个新行为先复现失败并排除环境因素，再做最小实现、重构并回归。已有行为若首跑即通过，保留为回归证据，不为制造失败改动实现。每组保留可复测的程序摘要、环境和原始结果索引，大文件存放在 `$CACHE_ROOT/TestResults/StreamRelay/`。

## 1. 真实入口与统计口径

- [ ] 1.1 **AC-07** 保存本地改动清单和 Linux Release 基线程序摘要。按 M1.5 参数用 OBS 推流，VLC 和 flv.js 各新建一次连接，确认两者都有首帧回调、场景 A 画面及 440 Hz 音频，关闭后无遗留连接。在 `docs/p1-hot-stream-startup.md` 记录环境、人工操作和复现步骤。
- [x] 1.2 **AC-VLC-01** 为 `tools/m15_report.py` 补最近秩、超时和小数边界用例，复现 500.001 ms 结果显示精度不足。最小调整结果输出，复算三组判定分别为 500 ms、无穷大、500.001 ms，重跑 `python tools/m15_report.py --self-test` 和新增测试。证据：`python -B -m unittest -v tests/m15_report_test.py` 6/6 通过，覆盖首帧统计和绝对落后门禁，`python -B tools/m15_report.py --self-test` 通过。
- [x] 1.3 **AC-VLC-02** 分别用 29 条、重复编号、混组和仅有 IDR 时间的样本复现误判。逐项补 P1 分组与唯一编号校验，验证缺项不能通过、真实超时仍计入分母，完整主测、原 10 次重连和 5 次冷启动均能正确汇总。同步记录格式与复算命令。证据：`validate_p1_records` 拒绝缺失和重复编号，接受含超时的完整 30 次组，测试 4/4 通过。
- [ ] 1.4 **AC-07** 用未优化的程序关闭额外跟踪，按固定间隔实测两种播放器各 30 次。核对独立连接、回调、完整编号、失败原因及 P95，保存全部原始样本。若本轮未复现慢样本，明确记录，不引用历史数据充当前测。

## 2. 定位关键帧附近的等待

- [ ] 2.1 **AC-VLC-03** 为订阅记录和窗口分类先补已知 DTS 样本，覆盖 0、299、300、799、800、1199、1200 ms、音频领先和时间戳回绕。逐项确认缺失或错分后补最小诊断，复核每条快照与对应连接、代次、媒体字节和首个 IDR 写出记录匹配，未命中和失败样本可追溯。
- [ ] 2.2 **AC-VLC-04** 用已知帧号、时间偏移和缺失配对的样本先验证探针能发现错配。补足帧号采样与时钟校准，回归中心颜色和音频判别。用同机 OBS 标记流和两个真实播放器核对首帧、5 秒时的落后量及发送字节，记录误差与未测原因。
- [ ] 2.3 **AC-VLC-03、AC-VLC-04** 在未优化版本两个窗口各采集 VLC 与 flv.js 各至少 5 次独立加入。按实际视频跨度核对分组，逐次对照快照、写出与显示，记录超 500 ms 次数及异常。把复现步骤、观察到的等待点和未证实的推断分列在验证文档。

## 3. HTTP-FLV 起播与隔离

- [x] 3.1 **AC-VLC-05** 在 `tests/process_test.py` 用通用 RTMP 对端发到真实 IDR 后暂停，真实 HTTP 客户端无后续推流即可读出完整起播数据。在 `tests/flv_test.cpp` 经生产 `post_task` 路径排空就绪任务，逐种覆盖上一组缓存状态与客户端标识，依据独立字节样本核对顺序、时间戳与无填充，记录可重跑命令。证据：Process.test_ac_vlc_05_paused_publisher_sends_current_idr_without_waiting 通过，FlvHttpSession.ACVLC05HotSnapshotUsesSingleWorkerTask 覆盖 VLC、普通和无 User-Agent 及上一 GOP 隔离，通过；起播任务由 4 次降为 1 次。
- [x] 3.2 **AC-VLC-06** 在 `tests/media_test.cpp`、`tests/flv_test.cpp` 驱动真实订阅与发送路径，逐个验证 0、299、300、301 ms 快照并发接入 N+1、短写及 `EAGAIN`。核对完整 Chunk、音视频顺序、截止包与负载字节总数，回归现有热流和发送队列用例。证据：MediaStreamHub.ACVLC06SnapshotDtsBoundariesAndSingleHandoff 覆盖四个边界并确认 N+1 只交付一次；PoolSlowReaderTest.AC04_SendQueueShortWriteAndScriptTagZeroCopy 覆盖短写、EAGAIN、EINTR 和完整 Chunk；Debug CTest 123/123 通过。
- [x] 3.3 **AC-VLC-07** 分别覆盖配置改变、时间线断裂、缓存超限和同键重推。用可控时钟及旧代次回调验证冷流唤醒、404/503/504、终止块和 EOF，重跑真实进程的停流重推，确认新连接不含旧媒体。证据：MediaStreamHub.AC10ConfigSwitchDiscontinuityRepublishAndOldGenIsolation、FlvHttpSession.AC13HttpFlvColdWaitEndReturns503AndHotEndReturnsTerminator 及 process_lifecycle 中重推隔离回归通过。
- [x] 3.4 **AC-VLC-08** 在 `tests/pool_slow_reader_test.cpp` 与进程测试中分别覆盖部分写出后的慢读恢复、超限关闭、槽位复用和迟到任务。检查 A 连续收流、B 恢复点或断开原因、发布进度、共享负载和在途计数回落，记录水位和资源基线。证据：PoolSlowReaderTest.AC04、AC05、AC06、AC07、AC08、AC09 及 process_lifecycle 的慢读恢复/硬关闭回归通过；完整 Debug CTest 123/123 通过。
- [x] 3.5 **AC-07、AC-VLC-03、AC-VLC-05、AC-VLC-06** 将实测等待点固化为可失败的管线测试，确认延迟所在环节后只修复已证实的起播问题。重构后复跑本组快测、暂停发布的进程闭环和真实短窗口播放，核对输出与队列限额不变。同步受影响的架构说明。证据：自动化快测、暂停发布进程闭环和同机 OBS/VLC/flv.js 候选短窗口均完成；同机 VLC 仍出现约 70–90 ms 与 1.75–1.89 s 双峰，flv.js P95 为 117.600 ms。随后在同一 OBS 热流上对照 `network-caching=0/100/300/1000`，并测得 HTTP 首字节 1.2–36.0 ms、首个载荷 1.2–36.1 ms，证实慢峰发生在 VLC 本地 FLV 探测或初始缓冲阶段。VLC 超过 500 ms 的原因已记录为未解决项，未以猜测继续改动或宣称整体达标。

## 4. 同条件复测与全面回归

- [ ] 4.1 **AC-07、AC-08、AC-VLC-01、AC-VLC-02** 使用候选 Release 和 500 ms GOP 发布端重跑同机主测各 30 次和独立冷启动各 5 次。复算双方主测第 29 项，核对两种播放器各自 ≤ 500 ms。逐项列出失败、版本、参数、RTT 和分布，冷启动单列。部分证据：同机 OBS/VLC 基线 30 次已完成，P50 72.867 ms、P95 1824.215 ms；原候选 2 秒 GOP VLC P50 83.209 ms、P95 1869.962 ms；基线 flv.js 30 次为 P50 10.000 ms、P95 66.900 ms；两版播放器进程冷启动各 5 次已完成；每轮重启 StreamRelay 的服务冷流对照各 5 次已完成，基线中位数 2254.942 ms、原候选中位数 2295.409 ms。候选 500 ms GOP 日志已确认 `keyint=15`，VLC 30 次首帧 P50 1273.524 ms、P95 1288.498 ms，flv.js 30 次 P50 16.700 ms、P95 102.300 ms；绝对落后样本结束值 1792 ms。flv.js 通过，VLC 首帧和绝对落后门禁仍失败，冷启动各 5 次对照仍需按 500 ms GOP 补齐。
- [ ] 4.2 **AC-VLC-03、AC-VLC-04** 重跑候选版两个窗口的带标记对照，核对每版每窗每播放器至少 5 次，列出慢样本、内容、画面落后量和发送字节的前后差异。两种播放器分别复验现行 AC-03 至 AC-06，包括 10 分钟连续播放、10 次重连、A 到 B 重推隔离。同步报告、README 与路线图中的实测结论和剩余缺口。部分证据：候选同机 VLC/flv.js 各 5 次均成功，VLC 中位数 81.820 ms 且出现 1859.980 ms 慢峰，flv.js 中位数 12.100 ms；VLC 与 flv.js 各完成 600 秒连续播放且无 stall，随后各完成 10 次重连，均为 10/10 成功；A/B 实播均已识别，A 为画面 A/440 Hz，B 为画面 B/880 Hz，B 连接未识别旧 A 内容；服务端重推隔离进程回归 1/1 通过；A/B 5 秒窗口已记录 HTTP 总字节、FLV 载荷和 `max_gap_ms` 稳定性代理。候选版新增 VLC 绝对落后量关联样本，A 为首帧/结束 `1000/1730 ms`，B 为 `0/857 ms`，但每个场景只有 1 个窗口，仍待补齐每窗至少 5 次。
- [x] 4.3 **全部场景** 在 Linux 分别配置、构建并执行 `debug`、`release`、`asan-ubsan` 和 `tsan` 预设的 CTest，检查测试数非零、无失败或插桩告警。执行仓库 OpenSpec 变更与全库严格校验。自审差异、日志脱敏、文档链接和各编号证据，分开记录自动化结果、真实播放和未验证项。证据：四套预设各 123/123 通过；`openspec validate optimize-hot-stream-startup --strict` 和 `validate --all --strict` 均通过 13/13；同机候选 OBS/VLC/flv.js 各 30/30 成功出帧，flv.js P95 117.600 ms 通过，VLC P95 1869.962 ms 未通过；新增 `absolute_lag_summary` 和 `--absolute-lag-gate`，A/B 诊断样本门禁结果为 P95/max `1730 ms`、`FAIL`；同机缓存对照和 HTTP 首字节诊断已记录于验证文档；跨主机诊断另行保存，未用于 AC-07 判定。
