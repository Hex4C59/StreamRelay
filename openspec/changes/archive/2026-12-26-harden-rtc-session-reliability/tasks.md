# Tasks: RTC 会话与撤权可靠性加固（StreamRelay）

## 1. 端点索引、重复 HELLO 与发布接管（AC-RTC-07、AC-RTC-08）

- [x] 1.1 先写失败测试：`tests/rtc_test.cpp` 新增同址同参重复 `HELLO`（`publishers`/`subscribers`/`generation` 不变、单包只扇出一次、`max_endpoints` 不重复占用）与同址不同参 `HELLO_DENIED` 用例，运行 `ctest --preset debug -R rtc_tests --output-on-failure` 确认失败原因
- [x] 1.2 将 `RtcServer` 端点表改为按 `(ip, port)` 索引并按 `(id, key)` 校验移除，实现重复 `HELLO` 幂等，回归 1.1 通过
- [x] 1.3 写失败测试并实现同流键另一地址发布接管：旧发布端点移除并 `detach` 旧连接、代次递增、计数归零、旧票据仍可重新 `HELLO`，回归该用例通过
- [x] 1.4 更新 `src/rtc/AGENTS.md` 的端点索引、重复 HELLO 与发布接管说明

## 2. 保活、空闲超时与票据失效区分（AC-RTC-09、AC-RTC-01）

- [x] 2.1 写失败测试：`tests/rtc_test.cpp` 覆盖 `PING`→`PONG`、未知地址 `PING` 无回复、周期 `KEEPALIVE`、空闲超时移除并发送 `TIMEOUT` 且原票据可重新 `HELLO`、票据过期仍 `HELLO_DENIED`，确认失败原因
- [x] 2.2 实现 `PING`/`PONG`、`TIMEOUT` 与 `expire` 改为 `detach` 不 `revoke`，回归 2.1 通过
- [x] 2.3 写失败测试并实现 `--rtc-idle-timeout-ms`（范围与依赖校验、传入 `RtcConfig`），同步 `README.md` 选项表，回归通过

## 3. 登记与撤权并发（AC-RTC-10）

- [x] 3.1 写失败测试：并发撤销与 `HELLO`/RTP 交错后，撤销返回即无转发与 `PONG`、不残留端点、计数为零，确认现行实现的失败原因
- [x] 3.2 实现预占端点 → `authorize` → 复核激活流程与同步 `post_task` 移除，回归 3.1 与既有撤销用例通过

## 4. 多流多订阅、单端清理隔离与旧代次清理（AC-RTC-11、AC-RTC-12）

- [x] 4.1 写失败测试：多流键互不串流、共享 `rtc_listen` 票据单端空闲超时不影响另一端、撤销只清理对应端点；实现并回归通过
- [x] 4.2 写失败测试：流清空后状态查询归零、`generation` 单调不复用、超过 `max_endpoints` 轮次的循环创建/替换/撤销/超时后诊断计数不增长；实现流与快照清理及只读诊断计数并回归通过

## 5. 进程测试、文档与全量回归（AC-RTC-13）

- [x] 5.1 扩展 `tests/rtc_process_test.py` 与 `tools/rtc_peer.py`（`PING` 保活），覆盖重复 `HELLO`、发布接管、空闲超时重连与多流多订阅真实 UDP 进程场景
- [x] 5.2 同步 `README.md`、`ARCHITECTURE.md`、`ROADMAP.md` 与 `src/rtc/AGENTS.md` 的 RTC 报文与选项说明
- [x] 5.3 在 WSL Linux 按 Debug、Release、ASan+UBSan、TSan 四套预设构建并运行 CTest 全量通过，记录命令与结果
- [x] 5.4 与 LiveMesh 适配器变更完成双项目真实进程联调，记录双方版本、覆盖操作与失败原因

## Workflow follow-up

- 开发者验收后同步 `openspec/specs/rtp-sfu-forwarding/spec.md` 并归档本变更。

## 验证记录（Verified → Accepted 2026-12-26）

- **开发者验收**：2026-12-26 明确验收本变更。

- **红灯记录**：实现前新增 6 项 `RtcServerTest` 单元用例全部失败（重复 `HELLO` 导致重复扇出、接管不清理旧端点、空闲超时撤销票据、授权与撤销交错残留端点、流状态不清理、共享票据超时）；`rtc_process_test.py` 新增 3 项进程用例在实现选项与协议后通过。
- **单元测试（Debug）**：`./build/debug/rtc_tests` 共 10 项全部通过（新增 `DuplicateHelloIsIdempotent`、`PublishConflictTakesOverGeneration`、`KeepalivePingIdleTimeoutSeparateFromTicketExpiry`、`RevokeDuringAuthorizeLeavesNoEndpoint`、`MultiStreamSharedTicketAndSingleEndpointCleanup`、`StreamStateCleanupLongRunAndEndpointCapacity`）。
- **四套预设**（WSL2 Ubuntu 24.04，GCC 13.3.0 / Clang 18.1.3，CMake 3.28.3）：`cmake --build --preset <debug|release|asan-ubsan|tsan> -j4` 与 `ctest --preset <preset> --output-on-failure` 全部 **105/105** 通过，含 `rtc_tests` 10 项与 `rtc_process_lifecycle` 5 个用例；ASan/UBSan 与 TSan 未见诊断。
- **双项目联调（AC-RTC-13）**：与 LiveMesh `retry-failed-media-revocations` 联调。`TestStreamRelayRTCMicRevokeRetryJointAC141`（2.33s）在真实 StreamRelay debug 进程前注入控制面撤权失败：`RevokeDenied` 后旧票据仍有效，恢复后重试使旧发布/订阅票据 `HELLO` 被拒，新场次 L2 票据不受影响；既有 `TestStreamRelayRTCMicJointAC135`（5.24s）回归通过（真实 RTMP 开播、麦位授权、RTP 转发 3 包、下麦/关播旧票据重放被拒）。日志与输出不含控制令牌或票据。
- **未验证项**：RTC 长时容量与多实例部署；ICE/DTLS/SRTP/SDP、RTCP、混流与转码；StreamRelay 重启后票据不持久化。
