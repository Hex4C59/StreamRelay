# Tasks

**状态**　Completed（2026-12-23 开发者基于四套预设 54/54 与独立构建 7/7 进程测试全绿验收放行并归档）。

每项行为严格按红灯（失败测试与原因确认）→ 最小实现 → 重构回归推进，记录测试名、失败原因、命令与通过证据。开发者验收、归档和 Git 提交不列为自动完成任务。

## 1. 有界分级内存池与只读负载引用

- [x] 1.1 AC-01 / AC-02 / AC-03 实现 `src/media/payload_pool.hpp/.cpp` 并升级 `src/media/packet.hpp` 与 `src/media/codec.*`，通过 `PoolSlowReaderTest.AC01_ZeroCopyFanoutSixteenViewers`、`AC02_PoolBlockNonReuseUntilLastRefDropped`、`AC03_PoolHardLimitAndOversizeAccounting`（16 路零复制指针一致、在途引用释放前不复用池块、64 MiB 全局硬上限拒绝与回收统计）。

## 2. 分散写发送队列与跨线程批量分发

- [x] 2.1 AC-04 实现 `src/net/send_queue.hpp` 与 `Connection`/`Worker` 分散写（`sendmsg`）路径，通过 `PoolSlowReaderTest.AC04_SendQueueShortWriteAndScriptTagZeroCopy` 及 `network_tests` 16/16 回归。
- [x] 2.2 AC-05 扩展 `src/net/inbox.hpp`、`src/net/worker.*` 与 `src/media/stream_hub.*` 支持跨线程共享帧批量投递与 `ConnectionId` 代次安全丢弃，通过 `PoolSlowReaderTest.AC05_CrossThreadGenerationIsolationReleasesStalePayload`。

## 3. 高低水位、按 GOP 跳帧恢复与配置重发

- [x] 3.1 AC-06 / AC-07 / AC-08 实现 `src/media/slow_reader.hpp/.cpp` 并接入 `src/protocol/flv/http_session.*` 与 `muxer.*`，通过 `PoolSlowReaderTest.AC06_PartialFrontUnitPreservedOnGopSkip`、`AC07_RecoveryResendsConfigAndMonotonicDts`、`AC08_HardLimitAndIdrTimeoutDisconnect`。

## 4. 并发压测、全量回归与验收放行

- [x] 4.1 AC-09 / AC-11 完成 `PoolSlowReaderTest.AC09_MultiThreadPoolStressNoLeakNoRace` 及 `tests/process_test.py` 的 `test_m21_slow_reader_recovery_and_hard_disconnect`（7/7 进程测试通过）。
- [x] 4.2 AC-10 在 WSL2 Linux 下通过 `debug`、`release`、`asan-ubsan`、`tsan` 四套 CMake 预设全量 CTest（均 54/54 通过，新代码零警告）及 `BUILD_TESTING=OFF` 的 `build/server` 独立构建。
- [x] 4.3 AC-12 已更新 `README.md` 并通过 `openspec validate add-pool-and-slow-reader-recovery --strict` 校验；2026-12-23 经开发者确认基于四套预设 54/54 与 7/7 进程测试全绿验收放行（未重复手工 OBS/VLC 实机复测，HTTP-FLV 线缆兼容性与 Script Tag `@setDataFrame` 零拷贝剥离由自动化测试全覆盖）。

## 验证记录

- **执行日期**：2026-12-23（WSL2 Linux，`/mnt/d/Projects/Applications/StreamRelay`）
- **四套 CMake 预设全量回归**：
  - `debug`（g++）：54/54 通过（4.55 s），新增代码零警告。
  - `release`（g++）：54/54 通过（4.41 s），新增代码零警告。
  - `asan-ubsan`（clang++）：54/54 通过（6.96 s），无内存泄漏/越界/UB。
  - `tsan`（clang++）：54/54 通过（6.84 s），无数据竞争。
- **独立服务构建与黑盒进程测试**：
  - `cmake -S . -B build/server -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release` 构建成功；`python3 tests/process_test.py ./build/server/streamrelay -v` 7/7 通过（3.367 s），包含 `test_m21_slow_reader_recovery_and_hard_disconnect`（验证临时慢读恢复后 FLV Tag 边界与 `PreviousTagSize` 100% 完整、彻底停读断开且不影响正常观众）。
