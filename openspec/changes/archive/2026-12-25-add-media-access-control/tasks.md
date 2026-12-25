# Tasks: 媒体访问控制与主动撤权（StreamRelay）

**状态（2026-12-25）：Accepted（已验收）。** 开发者于 2026-12-25 确认验收媒体访问控制实现、边界测试与修复；验收范围以本文件和[补充验证记录](../../../../docs/media-access-control-verification.md)为准。该目录及正式规格已归档并同步；此前“待核对/待验收”的冲突记录由本轮验收结论统一。下列勾选保留实施记录，不代表每项规格的所有边界均已覆盖。

## 1. 配置与票据存储（AC-01, AC-07, AC-08）

- [x] 红灯：新增 `tests/access_control_test.cpp`，覆盖票据登记/撤销/过期与用途/流键匹配；运行并核对失败原因
- [x] 绿灯：新增 `src/access/control.hpp/.cpp`，实现 `GrantStore`（不透明票据、用途、流键、有效期、活动连接登记、定时过期扫描）与启动参数解析
- [x] 重构回归：整理配置结构与错误码，运行网络测试与新增鉴权单测

## 2. 控制接口（AC-01, AC-02, AC-04, AC-05, AC-07）

- [x] 红灯：补充控制接口测试，覆盖 `X-Control-Token` 校验、`/control/v1/grants`、`/control/v1/grants/revoke`、`/control/v1/streams`、畸形输入、幂等
- [x] 绿灯：新增回环控制 HTTP 服务，仅处理三个端点；为 `PublishRegistry` 增加按流查询发布代次的方法；复用 `StreamHub` 的状态查询
- [x] 重构回归：限定请求与正文大小、读写超时和响应格式；修复非阻塞 fd 读取 `EAGAIN`、跨进程时钟统一为 Unix epoch 毫秒、控制端口绑定失败非零退出

## 3. RTMP 发布鉴权与主动停流（AC-01, AC-02, AC-05, AC-06）

- [x] 红灯：在 `tests/access_process_test.py` 中以 `NetStream.Publish.Unauthorized`、有效发布、真实就绪前后状态、撤销断流和旧票据重推为断言
- [x] 绿灯：在 `RtmpSession::handle_publish` 校验 `publish` 票据，失败发送错误状态并关闭；活动连接登记到 `GrantStore`，撤销或过期时经 `post_task` 执行 `close_now`
- [x] 重构回归：确认关闭后仍触发 `release_publish` 与 `on_publish_stop`，复跑 RTMP 与媒体测试

## 4. HTTP-FLV 与 HLS 播放鉴权（AC-01, AC-03, AC-04, AC-06）

- [x] 红灯：在 `access_process_test.py` 中补充无票据/错票据 `403`、有效票据播放、HLS 分片票据透传、撤销观看票据断流与同流其他观众不受影响的测试
- [x] 绿灯：在 `HttpFlvSession` 的 FLV、HLS 播放列表和分片入口统一校验 `watch` 票据与流键；HLS 分片 URL 透传票据；连接登记与 `on_close` 注销
- [x] 重构回归：确认未订阅/未回源前完成鉴权，复跑 FLV、HLS 与慢读隔离测试

## 5. 日志脱敏与全量回归（AC-09）

- [x] 红灯：断言标准输出与标准错误中不包含票据及控制令牌文本
- [x] 绿灯：所有拒绝、关闭与查询路径仅记录流键、用途、结果和原因
- [x] 重构回归：初次 Debug CTest 74/74 通过；2026-12-25 补跑 Debug、Release、ASan/UBSan、TSan 各 74/74 通过，独立服务进程测试 9/9、鉴权进程测试 2/2 通过。已有断言缺口与编译警告见补充验证记录。

## 6. 文档与自审

- [x] 更新 `README.md`、`ARCHITECTURE.md`、`ROADMAP.md`、`AGENTS.md`、`src/access/AGENTS.md` 及 OpenSpec 活动变更说明
- [x] 自审：检查无凭据输出、无跨线程直接关闭连接；联调中修复 `GopCache` 音频时间戳超前误清空视频 GOP 的问题并补回归测试

## 验证记录（技术验证，已验收）

### 初次实现与联调记录

- **环境**：WSL2 Ubuntu 24.04，g++ 13.3.0，CMake Debug 预设。
- **测试**：`cmake --build build/debug -j4 && ctest --test-dir build/debug --output-on-failure -j4` → **74/74 通过**（新增 `access_control_tests` 与 `access_process_lifecycle`，覆盖 `AC-01`–`AC-09` 的部分核心断言）。
- **与 LiveMesh 双项目联调**：配合 LiveMesh `add-real-media-authorization` 完成真实推流/拉流/单撤权/整场撤权的技术验证（详见 LiveMesh 对应变更的验证记录）。本轮未重新运行联调。
- **历史缺口**：初次仅运行 Debug，未运行 ASan/UBSan 与 TSan；原文将验收记为待完成，与后来出现的归档位置及路线图不一致。补测结果与验收状态分别记录，不以目录位置补推验收。

### 2026-12-25 补充回归

- **版本与范围**：`6562c05` 加本地未提交改动；本次只补验证与文档，不修改源码、测试断言或正式规格，不提交或部署。
- **环境**：WSL2 Ubuntu 24.04.4、GCC 13.3.0、Clang 18.1.3、CMake 3.28.3、Python 3.12.3、GoogleTest 1.17.0。
- **实际命令**：对 `debug`、`release`、`asan-ubsan`、`tsan` 分别执行 `cmake --preset <preset>`、`cmake --build --preset <preset> --parallel 4`、`ctest --preset <preset> --output-on-failure`。
- **结果**：Debug **74/74（17.63 s）**；Release **74/74（17.26 s）**；ASan/UBSan **74/74（21.14 s）**；TSan **74/74（20.63 s）**。核对鉴权库、鉴权单测及实际服务端已插桩，本次可见日志无 Sanitizer 运行时异常。
- **独立服务**：`cmake -S . -B build/server -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release`、`cmake --build build/server --parallel 4`；`python3 tests/process_test.py ./build/server/streamrelay -v` **9/9**，`python3 tests/access_process_test.py ./build/server/streamrelay -v` **2/2**。
- **证据**：`test-results/access-verification-20261225/baseline/`（Git 忽略）；逐 `AC` 映射、首轮命令转义失败、3 处未使用代码警告及完整复现命令见[补充验证记录](../../../../docs/media-access-control-verification.md)。
- **规格结构**：OpenSpec 2.4.1 `validate --all --strict --json` **11/11**；`validate --archived --strict --json` **10/10**（仅归档任务完整性，不代替验收）。

## 2026-12-25 鉴权边界测试与缺陷修复

- **范围**：开发者要求补齐现有鉴权场景测试。AC-01、03、04、06、07 新增入口拒绝矩阵、真实样本与播放器互通、撤权隔离、活跃发布到期、在途 HLS 中止、输入边界和并发用例；AC-02、05、08、09 回归原有契约。没有新增协议、修改正式规格或重新归档。
- **红灯与修复**：超长请求头、非法数值前缀、畸形请求和错误方法处理、未登记关闭任务仍放行的用例复现失败；修复并复测。校验与登记合并为同一锁内操作，保留已撤销票据至原到期时间。逐项结果、测试自身错误和修正、命令及证据见[补测报告第 8 节](../../../../docs/media-access-control-verification.md#8-鉴权边界测试与修复)。
- **全量回归**：与前一节相同的四套构建及 CTest 命令，各 **85/85**；独立服务原有进程测试 **9/9**、鉴权进程测试 **7/7**。日志 `test-results/access-verification-20261225/acceptance-final-2/`。ASan/UBSan、TSan 均已核对插桩，未见运行时诊断。
- **独立互通**：完整测试卡 GOP 经鉴权 HLS 的两种列表在 VLC 3.0.24 中分别解码 294、293 帧，均有 440 Hz 测试音；三个带票据下载的 TS 分片独立解码并验证内容。未重跑 LiveMesh、跨机或容量测试。开发者于 2026-12-25 确认验收；本次本地提交未推送或部署。

## 验证与验收边界（此前 74 项基线）

- 自动验证：已有 74 个 CTest 条目均执行，包括真实 socket 鉴权与撤流、到期、脱敏和无鉴权兼容路径；没有新增或削弱断言。
- 覆盖不足：鉴权 HLS 真实解码、撤销后另一观众持续收到新媒体、活动发布票据自然到期、鉴权输入完整边界矩阵及专门的并发/队列满交错尚未完整覆盖。不得因四套全绿就将这些场景记为已验证。
- 本次未运行 OBS/VLC/flv.js、跨机部署、鉴权 Origin–Edge、长时间或双侧压测，也未重跑 LiveMesh 联调。
- 开发者验收：2026-12-25 已确认验收；正式规格与归档保留，Git 本地提交已执行，未推送或部署。
