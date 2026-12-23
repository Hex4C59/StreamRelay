# Tasks

**状态**　Ready for Acceptance（全部实现、单元测试、双进程集成测试与 WSL2 四套预设实跑验证均已 100% 通过，待开发者验收）。

每项行为严格按红灯（失败测试与原因确认）→ 最小实现 → 重构回归推进，记录测试名、失败原因、命令与通过证据。开发者验收、归档和 Git 提交不列为自动完成任务。

## 1. 手写 HTTP-FLV 客户端解封装

- [x] 1.1 AC-01 / AC-02 实现 `src/protocol/flv/demuxer.hpp/.cpp`（增量 HTTP/1.1 响应头与 Chunked 解析 + FLV Header/Tag 解封装），编写逐字节分段、粘包、扩展时间戳、非 200 状态码与畸形负载拒绝测试。
  - 验证用例：`EdgeRelayTest.AC01_HttpFlvDemuxerByteByByteAndMerged`、`EdgeRelayTest.AC02_HttpFlvDemuxerRejectsErrorsAndMalformed`（四套预设均通过）。

## 2. 边缘回源状态机与可注入传输接口

- [x] 2.1 AC-03 / AC-04 / AC-05 实现 `src/cluster/edge_relay.hpp/.cpp`（`Idle/Connecting/Live/Grace/Backoff` 状态机、并发请求合并、单计时器指数退避+抖动、节点级并发配额），编写内存桩单元测试验证。
  - 验证用例：`EdgeRelayTest.AC03_ConcurrentFirstSubscribersCoalesceSinglePull`（并在 8 线程并发测试中捕获并修复了 `acquire_flv` / `touch_hls` 释放锁前同步激活 `StreamHub` 的并发竞态）、`EdgeRelayTest.AC04_FailureExponentialBackoffJitterAndDemandCancel`、`EdgeRelayTest.AC05_NodeWideMaxConcurrentPullLimit`。
- [x] 2.2 AC-06 / AC-07 / AC-08 实现无人观看宽限期重入与到期归零、HLS 请求间隙租约续期及 `relay_generation` 旧代次回调隔离，编写对应单元测试。
  - 验证用例：`EdgeRelayTest.AC06_GracePeriodReentryReusesUpstreamAndExpiryReleases`、`EdgeRelayTest.AC07_HlsLeaseRenewalSurvivesPollingGapsAndExpires`、`EdgeRelayTest.AC08_StaleGenerationCallbacksNeverPolluteRebuiltStream`。

## 3. 非阻塞上游客户端、Origin/Edge 启动模式与双进程回归

- [x] 3.1 AC-09 实现 `src/cluster/http_flv_upstream.hpp/.cpp`（非阻塞 TCP + `epoll`/`eventfd` 上游 HTTP-FLV 客户端，并在启动后台 I/O 线程时通过 `pthread_sigmask` 继承屏蔽 `SIGTERM`/`SIGINT` 确保 `signalfd` 优雅停机），扩展 `src/net/server.hpp/.cpp`、`src/protocol/flv/http_session.hpp/.cpp` 与 `src/main.cpp` 支持 `--role origin|edge`、`--origin`、`--origin-grace-ms`、`--origin-max-concurrent` 与统一装配。
  - 验证用例：`EdgeRelayTest.AC09_OriginEndpointParser` 及 `test_m31_origin_edge_relay_and_grace` 中的 Fail-Fast 参数校验与优雅退出断言。
- [x] 3.2 AC-10 在 `tests/process_test.py` 新增 Origin + Edge 双进程黑盒集成测试，验证并发 HTTP-FLV + HLS 观看只建 1 条上游回源、宽限期重入与到期断开归零。
  - 验证用例：`test_m31_origin_edge_relay_and_grace`（`process_lifecycle` 及 `build/server` 独立回归 9/9 通过）。
- [x] 3.3 AC-11 / AC-12 在 WSL2 Linux 下通过 `debug`、`release`、`asan-ubsan`、`tsan` 四套预设全量 CTest 及 `build/server` 独立构建，更新 `README.md` 并通过 `openspec validate add-edge-origin-relay --strict`。
  - 实跑证据：
    - `debug` (g++): **69/69 PASSED** (5.82s)，零新增告警。
    - `release` (g++): **69/69 PASSED** (5.78s)，零新增告警。
    - `asan-ubsan` (clang++): **69/69 PASSED** (8.72s)，零 ASan/UBSan 报错。
    - `tsan` (clang++): **69/69 PASSED** (8.63s)，零 TSan 竞态报错。
    - `build/server` (`-DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release`) + `python3 tests/process_test.py ./build/server/streamrelay -v`: **9/9 PASSED** (4.462s)。
    - 文档同步：已更新 `README.md` 并通过 `openspec validate add-edge-origin-relay --strict`。
