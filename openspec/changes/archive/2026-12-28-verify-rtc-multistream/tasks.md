# C4.4～C4.6 多流隔离与回环验证

Verified · 2026-12-27 已完成本机技术验证；Accepted · 2026-12-28 开发者验收。见[独立及联合报告](../../../docs/rtc-multistream.md)。

本轮已集中确认。竞态附加复验发现的工具发送问题已完成修复与复测。任务按表中顺序推进，新增行为先验证失败原因，修复后同条件复跑，再查相邻回归。已覆盖的行为保留实测，无需故意制造失败。每片核对接口及资源，更新本表、README、架构、路线图和目录索引。

## 可运行切片

| 编号 | 入口与真实闭环 | 先验风险与核对结果 | 基线 |
| --- | --- | --- | --- |
| AC-0 | 构建 Debug 并复跑 RTC 定向与联合单包用例 | 工具或旧产物不能替代本次构建 | C4.3 |
| AC-2 | 在回环控制面撤销已登记的一批权限 | 内存清单丢失导致撤权空成功 | AC-0 |
| AC-3 | 真实 UDP 对端发 RTP、SR、RR、NACK、PLI，再撤一票并清理全部 | 反馈串流、误清、代次复用 | AC-2 |
| AC-7 | 验证目标链路方向、负载及解除，重复接入和清理 | 超过来源容量、误损伤 | AC-3 |
| AC-8 | 独立全量构建、CTest 与 OpenSpec 严格校验 | 未启用插桩或零测试 | AC-7 |

## 进度

- [x] 0.1 AC-0 C4.3 基线
- [x] 2.1 AC-2 重启后的回收
- [x] 3.1 AC-3 四流同源标识隔离
- [x] 7.1 AC-7 受控回环损伤
- [x] 8.1 AC-8 四预设独立回归

## 验证记录

**Accepted（2026-12-28）**：开发者明确验收 C4.4～C4.6 多流隔离、精确分组撤权、停播缓存回收、受控回环损伤、视频暂存背压以及四预设独立回归与五端联合验证。设备与真实局域网仍未测。现行规格已同步至 `openspec/specs/rtp-sfu-forwarding/spec.md` 与 `openspec/specs/media-access-control/spec.md`，本变更已归档。

### AC-0 · 2026-12-27

- 两仓活动列表原为空。WSL 导出 CACHE_ROOT=/mnt/e/Cache，cmake --preset debug，cmake --build --preset debug --parallel 6，ctest --preset debug -R "[Rr]tc"。12/12，17.41 秒。证据 E:/Cache/TestResults/StreamRelay/c46-20261227/ac0-build.log。
- PowerShell 加载 E:/env.ps1，scripts/dev.ps1 doctor 与 build，scripts/itest.ps1 -Tags rtc_it -Run 'TestStreamRelayWindowsRTCWeakNetworkAC167/single-video-drop-up' -VerboseGo。21.978 秒通过。测量窗上行 820 收 819 发，定向丢 1，NACK、补发、期限内修复各增 1，残余 0，30.08 fps，122 样本 P95 33 ms。下麦 HTTP-FLV 471→541，两代停止双方帧池归零。证据 E:/Cache/TestResults/live-mesh/c46-20261227/ac0-{build,drop}.log。合成回环，未启用实机。下一步双路限额与隔离测试。

### AC-2 · 前置复现

- E:/Cache/TestResults/live-mesh/c46-20261227/ac2-restart-red.log 中 TestRTCConferenceRestartAC2 用同一隔离库和上游重启 Go 后台，已释放的两席中旧发布票仍可接入。下一步在真实回环进程验证授权登记、精确作用域、连接解绑、无关范围、错误请求拒绝、重复调用和失效票重放。

- [x] 真实回环进程新增 RtcProcessTest.test_exact_group_recovery_ac2。原 GET 404（E:/Cache/TestResults/StreamRelay/c46-20261227/ac2-scope-red.log），实现后 cmake --build --preset debug --parallel 6，ctest --preset debug -R "([Rr]tc|[Gg]rant|[Aa]ccess)" --output-on-failure，28/28，28.75 秒（同目录 ac2-scope-1.log）。测试含 5 票 4 个真实端点，精确撤 3 票关闭 2 端点，重复撤 0，防重放保留 3，未分组和同前缀异组仍可转发。错鉴权、空组、通配符、越长、篡改分组等均拒绝。下一步对接后台重启，随后四流独立验证。

### AC-3 · 四流独立

- [x] Debug 实际进程使用 16 个不同 UDP 地址、4 个单独流键、跨流同一视频 SSRC 与同一音频 SSRC。分别校验 12 路 RTP 与 SR 下行、RR/双轨 NACK/视频 PLI 反馈字节及实际收件人。单票仅清 1，余 11 路订阅继续，批量清 15，16 次重放被拒、端点 0。python3 -I -B tests/rtc_process_test.py /mnt/e/Cache/Build/StreamRelay/debug/streamrelay -v RtcProcessTest.test_four_streams_shared_ssrc_ac3，0.603 秒，E:/Cache/TestResults/StreamRelay/c46-20261227/ac3-four-1.log。未发现转发缺口，沿用现有路由。下一步四端联合和单一来源注入。

### AC-7 · 损伤工具

- [x] ac7-counter-red 中真实 UDP 已绑定时没有来源计数，原协议不能从外部核实阶段实占量。仅在 previous/current 增加 sources 与 capacity，跨阶段不重置来源。python3 -I -B tests/rtc_impairment_test.py tools/rtc_impairment.py -v，12/12，4.066 秒，E:/Cache/TestResults/StreamRelay/c46-20261227/ac7-counter-1.log。空载 0/8、单来源跨阶段 1/8、八来源 8/8、第九来源被拒且保留原八条。下一步 16 个端点仅代理 B 发布，核对真实损伤与解除。

- [x] 联合 ac7-network-1 四种子场景的方向、来源实占 1/8，无 mapping/socket 丢弃。首轮限带时 B 发布 6 秒 762 份 NACK 而有效 RR 0。保持本仓 64/128 限额，LiveMesh 端按轨限制 NACK 后 ac7-rr-real-1 受限窗 SR/RR 12/12，发布原包码率中位数 1349→596→910 kbps。首次五轮关播 ac7-cycles-1 有效授权和端点均清零，fd 16 不变，空闲 RSS 9404→20504 KiB。跨项目日志均在 E:/Cache/TestResults/live-mesh/c46-20261227。下一步独立验证已撤权且停止的分组推流在现有 RTC 联合进程中的媒体缓存。

- [x] 联合 ac7-soak-1 原 16 场 204.20 秒，空闲 RSS 9656→45368 KiB，线程 5、fd 16。独立 ac7-stopped-red 通过新观看票仍能读到旧已撤销场次的 TS，HTTP 200。ac7-release-red 两个单测缺少释放接口。增加仅 RTC 鉴权 Origin 启用的停播分片回收。查询权限与 HLS 互斥分开，释放前复查代次，已有读者持有只读引用。同键新增普通发布即使后来撤销也保守保留（ac7-legacy-red）。不清理仍可观看的场次。
- [x] ac7-release-1 完成重新开播但进程退出 -15。ac7-sig-red 单独复现向启用 RTC 的子进程发送 SIGINT 与 SIGTERM 后分别退出 -2 与 -15。先于 RTC 线程创建屏蔽停机信号，由 serve 的 signalfd 统一收取。ctest --preset debug -R "([Rr]tc|[Gg]rant|[Aa]ccess|[Hh]ls)" 37/37，33.40 秒，ac7-release-2。单跑 AccessProcess.test_scoped_stream_release_ac7 与 test_shutdown_with_rtc_worker_ac7，2/2，2.166 秒，ac7-stopped-1。下一步同条件 16 场联合复测、四预设回归。

- [x] 联合 ac7-soak-2 与首轮相同的 16 场通过，耗时 210.26 秒，空闲 RSS 7900→9644 KiB，首末 +1744 KiB，fd 16、线程 5 均不变，端点 0。活跃授权归零，保留 448 条到期前的撤销记录。证据 E:/Cache/TestResults/live-mesh/rtc-metrics-621498773/results.json。下一步延长复测及四预设验收。

### AC-8 · 回归隔离

- 初跑 ac8-debug-1 110/110，但遗漏既有 listen_address_lifecycle 和 auth_relay_process_lifecycle 会在 WSL 短暂绑定非回环及通配媒体监听。该批子进程已退出，无端口转发配置，不用这轮作隔离回归结论。改在 unshare -Urn 的新网络命名空间内仅启用 lo 和一个无外部连接的 dummy，路由 198.51.100.10 实际为 local dev lo，无默认路由，既有跨地址用例 5+4 项均执行（ac8-namespace-1）。
- ac8-debug-2 隔离时 RTC 进程脚本继承环境代理，6 件回环控制请求连接被拒。让 urllib 与现有访问控制脚本一样禁用代理，直接连接本次子进程。ac8-namespace-2 同环境 8/8 通过，5.982 秒。下一步重新执行全量四预设。

- [x] 相同隔离环境内分别执行 cmake --preset、cmake --build --preset ... --parallel 6 和 ctest --preset ... --no-tests=error --output-on-failure。ac8-debug-3，110/110，67.30 秒。ac8-release-1，110/110，57.51 秒，-O3 -DNDEBUG。ac8-asan-ubsan-1，110/110，62.77 秒，-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all。各 7 项进程与工具脚本内共 51 个测试，无跳过。下一步 TSan 和严格规格校验。

- [x] 同一网络隔离与检查下 ac8-tsan-1，110/110，59.22 秒，-fsanitize=thread -fno-omit-frame-pointer -fno-sanitize-recover=all。7 项脚本内 51 项无跳过，未发现 sanitizer 诊断。下一步严格校验并整理本地复现步骤。

- [x] ac8-strict-1，OpenSpec validate --all --strict，13/13。LiveMesh ac8-rtc-1 实际 Windows 与 WSL 联调 818.012 秒，顶层 24/24，覆盖 4 发布、12 订阅、同场撤权及 AC-167 全部 12 个子场景。下一步合并长测证据与运行边界。

- [x] 已把隔离与四预设步骤写入 docs/rtc-multistream.md，按文中三条 Python 命令在同一隔离环境复跑分组和四流 2/2、损伤 12/12、回收和关停 2/2，ac8-guide-1。下一步关联最终联调和规格复核。

- [x] AC-7 视频积压补测。ac8-hold-red 两例均因旧工具拒绝 hold-video 失败，复用限长队列、按序号放行及计数后 ac8-hold-1 14/14，4.635 秒。双向各 70 包跨批 FIFO，音频、反馈、控制及反向视频直通，非法参数与提前切换计数均核对。下一步 LiveMesh 独立五进程联调和四预设复跑。

- [x] 同一真实五端场景、同一工具，两轮均只有 B 的一个发布来源，暂存上行视频 170，切换、套接字及队列丢弃为零。客户端对照失败、修复后通过，LiveMesh ac8-hold-old、ac8-hold-new。下一步四预设全量与工具脚本复核。

- [x] ac8-debug-4 在隔离网络下新增工具场景后复跑，110/110，53.96 秒，7 个 Python 入口合计 53 项，无跳过。下一步 Release 和两套 sanitizer。

- [x] ac8-release-2，Release 110/110，61.05 秒，7 项脚本内 53/53，确认 -O3 -DNDEBUG 和独立网络，下一步 ASan/UBSan、TSan。

- [x] ac8-asan-ubsan-2，确认 address,undefined、-fno-omit-frame-pointer、-fno-sanitize-recover=all，110/110，66.47 秒，脚本 53/53，未发现插桩报错。下一步 TSan 及指南复核。

- [x] ac8-tsan-2，确认 thread、-fno-omit-frame-pointer、-fno-sanitize-recover=all，110/110，68.18 秒，脚本 53/53，无插桩诊断。本次工具更新后四预设完整通过，已更新 docs/rtc-multistream.md。下一步核对指南、规格和最终联合矩阵。

- [x] ac8-guide-2，按操作指南在隔离网络执行三条 Python 命令，分组和四流 2/2、损伤工具 14/14、清理和关停 2/2，耗时 1.837、4.605、1.961 秒。下一步最终联合数据与规格校验。

- [x] LiveMesh ac8-rtc-5 的五端联调和五组损伤已通过。四端 12 条订阅无损各约 30 fps，单视频包缺失后三接收者各修复 1，1 秒短断后恢复起点上界 181/178/179 ms，视频积压释放后为 199/194/210 ms。其他九路逐窗推进。数据见相邻仓库同名日志和 rtc-metrics-1214132752、2758092107、270620504，继续复核完整主包、连续关播和独立规格。

### AC-8 · 2026-12-27 最终复查

- [x] ac8-strict-2，OpenSpec validate --all --strict 13/13 通过。Debug、Release、ASan/UBSan、TSan 四预设分别 110/110，通过状态不含未隔离的第一次运行。
- [x] LiveMesh ac8-rtc-5 28/28，839.633 秒。ac8-soak-5 16 场 222.80 秒，转发器空闲 fd 始终 16，线程 5，活动授权与端点回到 0，448 条已撤销记录单列。对照[独立回归和联合实测](../../../docs/rtc-multistream.md)及两份外置差异清单。StreamRelay 技术验证结束，尚未开发者验收，不同步正式规格或归档。

### AC-7 与 AC-8 · 竞态附加复验发现工具发送失败

- LiveMesh ac8-rtc-race-5 的 BacklogAC7 失败，rtc-metrics-837293045。上行 968、转出 953、暂存 170、套接字丢弃 15，映射、队满及阶段切换丢弃为 0。三接收者恢复 180/177/199 ms，稳定队列 79/72/82 ms，但整项因工具丢包失败。该轮不能计通过。先核验回环 UDP 的瞬时写失败和工具的放行次序，不根据丢弃总数猜测具体 errno，不降低既有计数判据。保留此前通过的独立证据，复查后更新两仓回归。

- [x] StreamRelay ac8-udp-diag-1 与 ac8-udp-diag-2，同一套 127.0.0.1 非阻塞 UDP 在独立网络和 WSL 本机回环的突发结果不同。ac8-burst-live-red 直接调用旧工具 release_due，170 个 1200 字节合成包每批。默认发送缓冲区共 8 轮，7 轮发送失败，缩小缓冲区后 4 轮均失败，独立探针记录为 EAGAIN。不能倒推最早 15 包的 errno。ac8-burst-red 的队首保留、重试预算、阶段切换和反向地址均失败，ac8-burst-170-red 缺少延后计数。
- [x] 同流暂存阶段遇 EAGAIN 只保留到期队首，1 ms 后再尝试，整批共享 20 ms 窗口。控制、音频和其他模式不进入等待。ac8-burst-1 的 20 项全部通过，ac8-burst-live-1 原负载 12/12，2040 包按序收到，28 次延后，零套接字丢弃。诊断副本位于 E:/Cache/Temp/StreamRelay/rtc-proxy-20261227。LiveMesh ac8-tool-burst-red、ac8-report-burst-red 先确认计数丢失，修正后 ac8-tool-burst-1 为 3/3，ac8-report-burst-1 为 10/10。接下来按相同条件复验并重跑完整回归。

- [x] LiveMesh ac8-backlog-race1-6 至 3-6 三次五端视频积压单测均通过。依次 23.49、24.21、23.55 秒。工具各延迟 170 个包，上行 969/969、968/968、1037/1037，套接字丢弃、队满、切换和映射失败均为 0。第三次确实发生 1 次发送延后，最近 errno=11，成功恢复。三个目标的恢复上界逐轮为 147/139/154、148/133/148、83/76/47 ms。记录 rtc-metrics-6485858、2332768、3575768450。无门槛调整。
- 两仓均保存 ac8-source-inputs-6.json。相对第 5 轮，上游只改工具和对应测试，下游仅改联调工具读数与离线报表及测试。未改三种业务可执行文件的源代码。下一步用新工具重跑四预设和完整两仓联调。

- [x] ac8-debug-6、ac8-release-6 各 110/110，60.14、64.82 秒。7 个脚本合计 59 项，无跳过。继续插桩预设。

- [x] ac8-asan-ubsan-6、ac8-tsan-6 全部通过，110/110 与脚本 59/59，68.63、63.15 秒。两种插桩参数、四套已运行的脚本汇总、网络隔离与默认路由条件均已复核。继续操作指南、活动规格及修改后的五端完整复跑。

- [x] ac8-guide-6 隔离运行文档中的三组 Python 命令，2/2、20/20、2/2。ac8-strict-6 新增背压场景后仍通过 13/13。下游后续修正了音频线程调度，配对使用 LiveMesh 的 ac8-source-inputs-7.json。本仓构建输入保持 ac8-source-inputs-6.json。

- [x] 背压复核后的常规联合网络场景通过。LiveMesh ac8-rtc-7 已通过五端积压和 4 组损伤，种子 43，实际只占 1/8 映射。暂存上行视频 800 ms 时 1019/1019，暂存 170，错误丢弃与延后均为零。B 单包 1029/1028，三个目标各修复 1。短断一秒后 A/C/D 恢复起点上界 189/190/185 ms。另有下游媒体套件与多轮生命周期复验在进行中。

- 追加联合观察。真实五场复用并完全退出本轮客户端及后台后，在同一独立 StreamRelay 上每 10 秒查无内容的汇总计数。10 分钟观看、15 分钟发布与 RTC 的有效期保持默认。预期活动授权、端点始终 0，撤销保留由 140 经过 120 到 0，到 910 秒含过期待清扫亦为 0。无系统时钟、上游程序或票据时长调整，单独列证。

- [x] 附加竞态检查 ac8-rtc-race-7 的五端积压、定向单包、丢包和抖动、限带与短断全部通过。原失败场景当前上行收到并转出 1020，暂存 170、套接字丢弃 0。对照常规组 1019/1019，暂存 170。两组 15 个窗口均保持 9 条非目标链路逐窗双轨增长。

- [x] ac8-rtc-7 与 ac8-rtc-race-7 媒体包各 29/29，ac8-soak-7 和 ac8-soak-race-7 分别 205.642/216.248 秒通过。两个十六场各 82 次采样，空闲活动和 RTC 端点均为零，末次保留 448。上游报告已切换到当前构建数据和 rtc-review-e4o16av9。继续独立 32 场、真实后台竞态、诊断和自然到期观察。
