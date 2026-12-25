# 媒体鉴权补充验证记录

**日期：2026-12-25。验收状态：Accepted（开发者于 2026-12-25 确认验收）。** 第 1–7 节为补测前基线，保留当时的命令、结果与缺口；后续鉴权边界测试和修复见[第 8 节](#8-鉴权边界测试与修复)。验收范围与边界见第 8 节末尾。

**基线范围：** 当前工作区的验证与记录收尾，不新增功能，不提交或部署。

## 1. 结论与状态

- 当前鉴权改动的 Debug、Release、ASan + UBSan、TSan 四套构建及全量 CTest 均 **74/74 通过**。独立 Release 服务（`BUILD_TESTING=OFF`）的原有进程测试 **9/9 通过**，鉴权进程测试 **2/2 通过**。
- 这是对**现有自动化测试**的补充回归，不等同于全部验收场景均有完整断言。第 4 节逐项列出实际覆盖与缺口，未补写历史红灯证据，也未新增或削弱测试断言。
- 当前源码基于 StreamRelay `6562c056acecd6cb193ab060753cda7b0210aaff` 加本地未提交的鉴权与 GOP 时间线修改。本轮仅修改验证文档及现状说明，保留已有源码和测试改动。
- **基线记录时的状态：开发者验收状态待核对。** 本轮开始时，路线图写“已验收”，任务记录写“待验收、未同步、未归档”，但归档目录与 `openspec/specs/media-access-control/` 已存在。当时保留此差异；2026-12-25 开发者已确认验收，结论见第 8 节末尾。
- 本轮授权“先补验证与记录”不构成功能验收、Git 提交、推送或部署授权。

## 2. 环境与证据

| 项目 | 本次实际环境 |
| --- | --- |
| 系统 | WSL2 Ubuntu 24.04.4 LTS，Linux `6.18.33.2-microsoft-standard-WSL2` |
| Debug / Release | GCC `13.3.0` |
| ASan + UBSan / TSan | Clang `18.1.3`，各自独立构建目录 |
| 构建与脚本 | CMake `3.28.3`，Python `3.12.3` |
| 测试依赖 | 项目缓存 GoogleTest `1.17.0`，本次未下载依赖 |
| 规格工具 | 本项目 `.agents/` 下 OpenSpec `2.4.1`，禁用遥测 |
| 网络 | 测试程序自己的回环 socket，未启动 LiveMesh 或访问业务数据库 |
| 环境隔离 | 验证脚本取消继承 `STREAMRELAY_CONTROL_TOKEN`，鉴权用例使用自身测试凭据 |

原始日志在 Git 忽略目录 [`test-results/access-verification-20261225/baseline/`](../test-results/access-verification-20261225/baseline/)，包括 `environment.log`、四套预设日志、`server.log` 与 `summary.txt`。本机编排脚本为 `test-results/access-verification-20261225/run.sh`，不是服务端依赖。

首次使用内联 Windows → WSL shell 命令时发生参数转义错误，预设名丢失，CMake 没有使用项目预设，误命中外部 GoogleTest 1.11.0；该轮未执行四套 CTest，**不计作产品红灯或四套回归结果**。改为本地 Bash 脚本并通过 `wsl.exe --exec` 调用后完成以下有效验证。首轮独立服务测试虽通过，仍在有效批次中重新执行。

## 3. 实际命令与结果

有效批次在仓库根目录通过以下命令启动；脚本顺序执行四套配置、构建、CTest，再运行独立服务测试，并保存各阶段退出码。

```powershell
wsl.exe -d Ubuntu-24.04 --cd /mnt/d/Projects/Applications/StreamRelay --exec bash test-results/access-verification-20261225/run.sh test-results/access-verification-20261225/baseline
```

各预设实际执行 `cmake --preset <preset>`、`cmake --build --preset <preset> --parallel 4`、`ctest --preset <preset> --output-on-failure`，不跳过用例；CTest 使用预设的 `noTestsAction=error`。

| 预设 / 套件 | 结果 | 测试耗时 | 证据文件 |
| --- | --- | --- | --- |
| `debug` | 74/74，退出码 0 | 17.63 s | `baseline/debug.log` |
| `release` | 74/74，退出码 0 | 17.26 s | `baseline/release.log` |
| `asan-ubsan` | 74/74，退出码 0 | 21.14 s | `baseline/asan-ubsan.log` |
| `tsan` | 74/74，退出码 0 | 20.63 s | `baseline/tsan.log` |
| 独立服务 + `tests/process_test.py` | 9/9，退出码 0 | 4.440 s | `baseline/server.log` |
| 独立服务 + `tests/access_process_test.py` | 2/2，退出码 0 | 2.856 s | `baseline/server.log` |

每套 CTest 中的 `access_process_lifecycle` 是 **1 个 CTest 条目、内含 2 个 Python 用例**，不将其重复计入 74。独立服务复测单列，不声称增加了新的场景覆盖。

独立服务实际执行以下命令，均由上述脚本调用；需要手工复现时在项目根目录依次运行：

```powershell
wsl.exe -d Ubuntu-24.04 --cd /mnt/d/Projects/Applications/StreamRelay --exec cmake -S . -B build/server -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release
```

```powershell
wsl.exe -d Ubuntu-24.04 --cd /mnt/d/Projects/Applications/StreamRelay --exec cmake --build build/server --parallel 4
```

```powershell
wsl.exe -d Ubuntu-24.04 --cd /mnt/d/Projects/Applications/StreamRelay --exec python3 tests/process_test.py ./build/server/streamrelay -v
```

```powershell
wsl.exe -d Ubuntu-24.04 --cd /mnt/d/Projects/Applications/StreamRelay --exec python3 tests/access_process_test.py ./build/server/streamrelay -v
```

### Sanitizer 插桩与编译警告

核对两套构建的 `CMakeFiles/*/flags.make` / `link.txt`：`streamrelay_access`、RTMP / FLV 库、`access_control_tests` 及实际服务端 `streamrelay` 使用相应的 `-fsanitize=address,undefined` 或 `-fsanitize=thread`，并带 `-fno-sanitize-recover=all`。进程测试由 CTest 传入该预设生成的服务端，而不是旧 Release 二进制。

本次通过用例的可见日志中未出现 ASan/UBSan 运行时错误或 TSan 竞争报告；这只约束此次执行路径，不代表穷尽生命周期或并发交错。

编译记录有以下 **3 处警告**，没有关闭警告、改断言或修改源码来掩盖：

- `src/access/control.cpp`：未使用函数 `send_all`。
- `src/protocol/flv/http_session.cpp`：`authorize` 的参数 `req` 未使用。
- `tests/rtmp_test.cpp`：既有测试的局部变量 `consumed` 未使用。

## 4. 验收编号与实际覆盖

下列编号均指 StreamRelay `media-access-control`。结果为本轮四套运行中的现有测试结果，不把测试名含有编号等同于完整覆盖规格。

| 编号 | 用例与已核对断言 | 结果及边界 |
| --- | --- | --- |
| AC-01 | `GrantVerifyRevokeAndExpire` 核对用途、流键、无效票据；`test_ac07_ac01_startup_config_and_unauthorized_requests` 核对 RTMP Unauthorized、部分 FLV/HLS 403 组合及发布者/订阅者无新增 | 已有断言通过；各协议入口的错用途、错流键、过期等全组合矩阵未穷举 |
| AC-02 | `test_ac02_ac03_ac04_ac05_ac06_ac09_full_lifecycle` 区分 publish 后未就绪、视频配置和 IDR 后就绪，检查发布代次及撤销后状态 | 已有断言通过；不将发放地址或 TCP 建连当作媒体就绪 |
| AC-03 | 同一生命周期用例验证有效 FLV、M3U8 及 TS 请求、分片票据透传与错流键拒绝；原有 `hls_tests` / `process_lifecycle` 验证 TS 结构与重推 | 通过；鉴权用例仅检查分片响应与 TS 同步字节，未通过标准播放器实际解码鉴权 HLS |
| AC-04 | 撤销 T1 后 EOF、重新访问 403、重复撤销 `closed=0`、订阅者数下降，保留 T2 | 通过；未在撤销后持续发送并逐帧断言 T2 新收到的媒体，不能仅凭订阅数宣称另一观众持续播放已完整验证 |
| AC-05 | 撤销发布后发布者 EOF、流状态清理、观众 Chunked 结束、旧发布票据拒绝、新票据取得新代次 | 通过 |
| AC-06 | 短期观看票据到期后活动 FLV 连接关闭、旧票据 403、订阅者数下降；单测核对过期清理 | 通过；未单测活动发布票据自然到期及长时间 HLS 下载中的到期关闭 |
| AC-07 | 控制令牌缺失/错误、缺字段 400、错误方法 405、未知路径 404、重复登记/撤销、控制端口绑定失败非零退出 | 通过；超长头/正文、逐字节截断、专门的并发登记/撤销和任务队列满场景尚无完整鉴权回归断言 |
| AC-08 | 原有 `process_lifecycle` 9 项与协议单测在无控制参数下运行，覆盖发布、HTTP-FLV/HLS、慢读、重新发布和 Origin–Edge | 通过；本轮没有重新启动 OBS、VLC、flv.js 做真实客户端验收 |
| AC-09 | 四套全量 CTest、鉴权进程退出状态及输出不含测试票据 / 控制令牌的断言 | 通过；所有 74 个条目均执行，不含长时间压测和 LiveMesh 业务测试 |

此外，`MediaStreamHub.AC10ConfigSwitchDiscontinuityRepublishAndOldGenIsolation` 中已有“音频时间戳短暂领先视频不清空视频 GOP”的回归断言在四套预设中通过；该修复是本轮开始前已有的工作区改动。

## 5. 历史联调与本次验证分开记录

本轮仅只读核对 LiveMesh 的适配器接线、记录和本机证据；**未启动或修改 LiveMesh，未重跑双项目联调**。

- 核对时 LiveMesh HEAD 为 `924e8b3c5ef6f99086bc2fb8cb705b052b397560`（短引用 `924e8b3`），含本地鉴权改动；历史联调记录没有固定完整的双仓工作区快照，因此不能仅凭 HEAD 复原该次未提交版本。
- LiveMesh `add-real-media-authorization` 历史记录写明：WSL Origin 鉴权 + Go 真实适配器 + 两个 Windows 客户端，覆盖实际发布、拉流解码、真实 ready、单观众撤权、整场停流、旧票据拒绝和脱敏。
- 本机 `../live-mesh/test-results/real_media_auth_demo/summary.json` 与记录相符：离房后订阅者 1→0、重新入房后 0→1、关播后发布状态为 false 且订阅者为 0、无效票据 HTTP 403、检查项未见令牌泄漏。
- 该证据中的“重新观看”为主动 leave / join，不替代异常断线窗口内换发票据的端到端验证。LiveMesh `sessiontest` 整套在历史记录中也明确未执行。
- 票据不持久化、重启后需重新登记，是当前边界；业务侧重登/恢复策略需另行验证。服务端不主动向业务侧推送意外断流事件，不能据此推定业务场次自动结束。

历史来源：LiveMesh [`add-real-media-authorization` 验证记录](../../live-mesh/openspec/changes/archive/2026-12-25-add-real-media-authorization/tasks.md#验证记录技术验证待开发者验收)。StreamRelay 侧已于 2026-12-25 验收；LiveMesh 侧记录仍按其仓库状态核对，不用技术演示替代开发者结论。

## 6. 本次未做与能力边界

- 跨物理机部署、监听地址配置：RTMP / HTTP 仍只绑定回环。
- 鉴权 Origin–Edge：Edge 回源请求没有票据，不能直接从开启鉴权的 Origin 拉流；本轮没有改变这一行为。
- 长时间稳定性、鉴权/HLS 高并发、LiveMesh M4 双侧容量测试：本轮未运行。历史 M3.2 是无鉴权 HTTP-FLV 回环与 15–20 秒稳态样本，不能外推。
- VLC 热流首帧 P95 超标、HLS 标准播放器实际解码、真实客户端恢复：本轮未复测或优化。
- 第 4 节所列断言缺口尚未补齐；本轮只补跑现有套件，不将缺失用例标成通过。
- 补测阶段未新增功能提案、未变更正式规格语义、未重新归档；验收与本地提交在补测完成后另行记录。

## 7. 规格与文档检查

本项目 OpenSpec `2.4.1` 已执行：

- `list --json`：当前活动变更 0 项（鉴权目录原已位于 `archive/`）。
- `validate --all --strict --json`：**11/11 现行规格通过**。
- `validate --archived --strict --json`：**10/10 归档任务完整性检查通过**。该检查验证任务勾选，不证明功能实现、场景覆盖或开发者验收。

同步修正 README 的 4096 媒体连接槽位、64 待交接连接、8192 定向出站任务、32768 连接工作任务；更新架构开头的实现阶段、路线图与协作说明，明确回环监听、回源鉴权限制和鉴权验收状态。保留 M0–M3.2 的历史验收结论。

文档更新后再次执行 Linux Debug 配置、构建与全量 CTest，**74/74 通过（17.26 s）**；现行规格与归档任务严格检查再次分别 **11/11、10/10 通过**。`git diff --check` 通过。

恢复中断后的收尾时，核对首轮转义失误产生的文件及时间，已将源码根目录的 `CMakeCache.txt`、`CMakeFiles/`、`DartConfiguration.tcl` 和 WSL 根目录的三份编排日志移至 Git 忽略目录 `test-results/access-verification-20261225/orchestration-failed/`。文件内容保留，未删除、未加入版本控制；未触碰原有 `build/`、源码或规格。

## 8. 鉴权边界测试与修复

2026-12-25，按开发者要求“补齐鉴权测试”，在同一工作区、同一环境下补充现有契约的断言，并修复复现的缺陷。不新增协议，不变更正式规格，不重新归档。以下结果以本轮为准；第 1–7 节是变更前的历史记录。

### 控制接口与连接登记

| 场景 | 首次验证与原因 | 修复及回归 |
| --- | --- | --- |
| AC-07 `AC07HeaderAndBodySizeBoundaries` | 8193、9216 字节请求头未返回 400；旧逻辑仅在继续读取前检查长度，最后一次读到终止符时跳过限制。 | 按头部结束位置计数，含末尾空行。8192 字节通过，超限拒绝；正文 4096/4097 字节分别通过/拒绝。 |
| AC-07 `AC07RejectMalformedNumericFields` | `Content-Length` 和 `expires_at_ms` 只解析数字前缀，尾随字符仍能登记。 | 检查完整消费及溢出，畸形值返回 400，不写入票据表。 |
| AC-07 `AC07RejectMalformedFormAndRequestFraming`、`AC07WrongMethodOnKnownEndpoint` | 畸形字段、重复头、错误版本等可被忽略；已知路径用错方法返回 404。 | 拒绝错误格式、重复参数、重复头和不支持的传输编码；已知端点方法错误返回 405。未知路径的 GET 仍为 404。 |
| AC-07 `AC07SegmentedTruncatedAndCoalescedRequests` | 原实现通过。 | 单字节发送、头部/正文截断、拼接第二条请求、后续正常请求；不执行追加的撤销。 |
| AC-04/05 `AccessAC04RejectsUntrackedViewerBeforeRelay`、`AccessAC05RejectsUntrackedPublisher` | 缺少可用关闭任务时，原会话仍进入发布或触发回源；原 `verify` 与 `attach` 分离，登记失败不反馈。 | `GrantStore::authorize` 在同一锁内完成校验与登记，失败不接纳。`AccessAC05DuplicatePublisherDetachesOnlyRejectedConnection` 验证重复发布仍返回 BadName，撤销只投递给原发布者。 |
| AC-04/07 `AC07ConcurrentRegisterRevokeAndExpire`、`AC07RevokeWhileAuthorizingClosesOrRejects` | 首版并发测试错误地要求所有条目清空、被拒绝的连接也收到关闭任务；试改过早清除撤销条目导致原测试失败。不是产品红灯。 | 恢复撤销记录保留到原到期时间、重复登记不能恢复旧票据；8 线程并发登记/撤销/扫描，400 轮授权与撤销交错，逐轮断言成功授权恰好投递一次、拒绝不登记，重复撤销无新增投递。 |
| AC-04 `AC04FullWorkerQueueStillClosesRevokedConnection` | 原 Worker 兜底路径通过。 | 在所属线程内填满 32768 个普通任务，撤销返回投递数 0，但对端 3 秒内收到 EOF，票据失效。`closed` 不等同于对端已断开数。 |

日志在 `test-results/access-tests-20261225/cpp/`，按 `header-boundaries`、`numeric`、`framing`、`untracked` 记录红绿结果；`concurrency-final.log`、`queue-debug.log`、`duplicate.log` 记录并发、队列及重复发布回归。`ctest --preset debug -R 'Access(Control|Endpoint)Test|AccessAC0[45]' --repeat until-fail:5 --output-on-failure` 的 13 个用例连续 5 轮通过（重复发布用例在此后单独验证）。

### 进程级验证与样本

`tests/access_process_test.py` 的 `access_process_lifecycle` 从 2 项扩为 7 项，新增以下 5 项。真实 socket 只走本机回环；每组使用独立进程及测试票据。

| 场景 | 验证内容 |
| --- | --- |
| AC-01 `test_ac01_ticket_state_matrix_all_entrypoints_and_healthy_stream_continues` | 缺失、伪造、错用途、错键、过期、已撤销，分别检查 RTMP 发布与 FLV、两种 M3U8、TS 分片。拒绝后检查 EOF、无新增发布或订阅，原发布代次不变，健康观众的 12 个新帧逐项匹配。 |
| AC-03 `test_ac03_fixture_scene_a_flv_and_hls_authenticated_delivery` | 首个 IDR 后中途加入，比较缓存及实时 FLV 视频标签的时间戳和完整负载。两种列表逐个读取带票据的分片，验证 HTTP 200、188 字节对齐、同步字节与首包 PAT。撤权后原列表及分片地址均返回 403 并关闭。 |
| AC-04 `test_ac04_revoked_watch_two_same_ticket_connections_and_other_ticket_media_continues` | 同一票据的两条连接在撤销前各收到 12 帧，撤销返回 2 且两端 EOF，重试 403，重复撤销返回 0。另一个票据的观众仍连续接收全部 16 个新帧，逐帧比对时间戳及字节，HLS 分片也可继续获取。 |
| AC-06 `test_ac06_publish_natural_expiry_ends_subscriptions_and_republish_generation` | 1800 ms 发布票据自然到期，发布端 EOF，状态清理，观看端收到 Chunked 终止块；旧票据不能重推，新票据取得新代次并就绪。 |
| AC-04/06 `test_ac04_ac06_hls_inflight_large_segment_aborts_on_revoke_and_expiry` | 先完整下载一个约 4 MB 的分片确定长度，再让两个独立请求仅读头部。分别在撤销后、2200 ms 票据到期并留出扫描时间后读取余量。两者均须在限时内收到 EOF 或 RST，累计正文小于完整长度一半，再请求均为 403。 |

样本 [`tests/fixtures/hls_scene_a_sample.flv`](../tests/fixtures/hls_scene_a_sample.flv) 是 [M1.5 场景 A](m1.5-acceptance.md#1-环境版本与推流参数) 的本机 OBS 合成测试卡与 440 Hz 测试音片段，无外部媒体。保留原始 FLV 头、元数据、配置、时间戳 0/1999/3999 ms 的 3 个 IDR 及各自后续 2 个视频帧和 8 个 AAC 帧，标签原字节不变。共 36 个标签、79263 字节，SHA-256 `1833ea11f519a89ffb8b0a2ac124b48a11a54951eccb968f5f3d2407f2803b5b`。本机提取记录为 `test-results/access-tests-20261225/fixture-provenance.json`；CTest 直接读取样本，不需要原始录制或播放器。

首次进程用例的分片尺寸估计、时间戳比较方向、FLV 负载偏移及 PAT 字段偏移有误（`run1-all-tests.log`、`run-fixture-test*.log`）。修正测试数据和解析后改用精确帧序列比较。冷流等待者不计入订阅者，因此按首个 IDR 就绪后再订阅，避免用固定延时猜测接入时机。这些是测试问题，不作为服务缺陷。

### AC-03 独立播放器互通（不计入 CTest）

首轮用缩减样本重复发送 IDR 和少量音频，VLC 两种列表均有音频、视频回调为 0；直接对持续直播执行 ffprobe 也在 30 秒超时。**这轮不算视频通过**。复测换用同一场景的完整原始 GOP（每组 60 帧，含 1 IDR、59 P 帧和连续 AAC），用 Windows 客户端访问 WSL2 Debug Origin 的回环端口。服务端收到 840 个视频、1303 个音频消息。未重新启动 OBS，也未启动 LiveMesh。

- 无票据的列表和分片均为 403；带观看票据的两种列表均为 200，分片地址携带同一票据。撤销后再次访问原列表和分片均为 403。服务端正常退出，输出未出现测试凭据。
- 通过鉴权下载的 3 个 TS 分片分别为 664392、696352、696352 字节，长度与 HTTP 响应一致。Windows 本地 ffprobe / FFmpeg 8.1.1 仅作为独立检验客户端，逐片识别 H.264 1280×720 和 AAC 48 kHz 双声道，各片解码退出码 0、无解码错误。拼接后解码 180 帧，中心像素 RGB `(254,0,0)`，左上白字区域 297 个白色采样像素；音频 5.973 秒，主频 440 Hz。服务端不依赖外部解码器。
- VLC 3.0.24 直接播放两种鉴权 HLS 地址，各约 10 秒。`index.m3u8` 回调 294 帧，`<stream>.m3u8` 回调 293 帧，均为红色测试卡；两次各 219 个音频块判定为 440 Hz，均无播放错误。首次视频回调分别为 149.4、120.5 ms，仅为单次观测，不是延迟分位数，也不替代 M1.5 的 HTTP-FLV 首帧统计。

本机证据：`test-results/access-tests-20261225/hls_interop_result.json`（播放器回调数据单独核对，脚本退出码只判定分片解码和访问控制）、`hls-interop-run.log`、`hls-downloaded/`。本机可在 Windows 原生 Python 下运行 `python test-results/access-tests-20261225/hls_interop_verify.py`，需已有 WSL2 回环互通、Debug 服务、M1.5 原始测试流、本地 VLC 及检验工具。该脚本和完整录制仅为本机证据，不是常规测试依赖。

### 最终回归与验收边界

在第 2 节环境中，以第 3 节的相同构建和测试命令运行最终脚本。提交前最后一次完整运行（含缩进整理与最终文档）的日志在 `test-results/access-verification-20261225/acceptance-final-2/`（此前同结果批次在 `test-results/access-tests-20261225/final/`）。实际调用：

```powershell
wsl.exe -d Ubuntu-24.04 --cd /mnt/d/Projects/Applications/StreamRelay --exec bash test-results/access-verification-20261225/run.sh test-results/access-verification-20261225/acceptance-final-2
```

| 构建 | CTest 结果 | 耗时 |
| --- | --- | --- |
| Debug | 85/85 | 24.72 s |
| Release | 85/85 | 24.59 s |
| ASan + UBSan | 85/85 | 29.24 s |
| TSan | 85/85 | 28.72 s |

比基线多 11 个 C++ CTest 条目；7 个 Python 鉴权用例仍共用一个 `access_process_lifecycle` 条目。独立 Release 服务的 `process_test.py` 9/9（4.497 s）、`access_process_test.py` 7/7（9.654 s），各阶段退出码均为 0。核对 `streamrelay_access`、`streamrelay`、`access_control_tests`、`rtmp_tests`、`flv_tests` 的插桩选项；本次日志未见 Sanitizer 诊断。第 3 节的三处未使用代码警告已处理，受影响目标重编译未再报告这些警告。

AC-02、AC-05、AC-08、AC-09 保留原有回归，另核对活动流的状态和代次、正常退出与测试凭据脱敏。此次结果限于单机回环；未验证跨机、鉴权回源、长时间鉴权容量、LiveMesh 联调或业务异常恢复。不把通过的用例视为对全部并发交错、播放器和部署环境的保证。

**验收结论（2026-12-25）：Accepted。** 开发者确认验收本次媒体访问控制实现、边界测试与修复。验收范围包括本报告第 8 节新增的 AC-01、AC-03、AC-04、AC-06、AC-07 边界测试与修复、四套全量回归（各 85/85）、独立 Release 进程测试（9/9 与 7/7）及 VLC 鉴权 HLS 互通；AC-02、AC-05、AC-08、AC-09 以原有回归为准。跨机部署、鉴权 Origin–Edge、长时间/高并发容量、LiveMesh 重跑和 M1.5 VLC 首帧优化不在本次验收范围。验收后完成本地 Git 提交，未推送或部署。
