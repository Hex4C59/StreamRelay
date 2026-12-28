# C4.4～C4.6 多流隔离验证

本记录对应 StreamRelay `83ab51c85d65d3597d46c375f59d5a0b2c3b9f6f` 上的本地差异。技术测试使用本机回环、合成媒体和隔离的进程。C4.4～C4.6 已于 2026-12-28 验收，现行规格已同步，变更已归档。参见[归档设计](../openspec/changes/archive/2026-12-28-verify-rtc-multistream/design.md)和[归档任务记录](../openspec/changes/archive/2026-12-28-verify-rtc-multistream/tasks.md)。

## 服务端能独立证明什么

| 场景 | 验证对象 | 结果和证据 |
| --- | --- | --- |
| AC-0 | 本轮 Debug 构建，RTC 定向 CTest | 12/12，17.41 秒。`ac0-build.log` |
| AC-2 | [精确分组撤权](../tests/rtc_process_test.py) | 旧接口缺失时统计查询 404。5 张票、4 个 UDP 端点中只撤目标 3 张并关闭 2 个端点，再撤为 0。未分组、相邻前缀均正常。`ac2-scope-red.log`、`ac2-scope-1.log` |
| AC-3 | 同 SSRC 跨流，逐字节及实际收件人核查 | 4 个流键、16 个不同 UDP 地址，每流独立发布代次。12 条订阅均收到对应音视频 RTP 与 SR。RR、双轨 NACK、视频 PLI 只回对应发布者。撤一个订阅后余下 11 条仍可接收，撤余下 15 票，16 个旧端点重放均被拒。`ac3-four-1.log` |
| AC-7 | [损伤工具](../tools/rtc_impairment.py)及[套接字测试](../tests/rtc_impairment_test.py) | 初始 0/8、单来源跨阶段 1/8、满载 8/8，第九个来源拒绝且正常八路仍可用。12/12。`ac7-counter-red.log`、`ac7-counter-1.log` |
| AC-7 | 视频积压定向释放 | 双向各 70 包跨批验证顺序、定时、参数和提前切换，整套 14/14。`ac8-hold-red.log`、`ac8-hold-1.log` |
| AC-7 | [停止后的媒体引用](../src/protocol/hls/hls_manager.cpp)、[关停](../src/net/server.cpp) | 旧版停播后用新观看票仍能读到旧 TS，启用 RTC 时 SIGINT、SIGTERM 偶发直接终止。修复后分片与停机实测 2/2，相邻 CTest 37/37。`ac7-stopped-red.log`、`ac7-sig-red.log`、`ac7-stopped-1.log`、`ac7-release-2.log` |

[四流用例](../tests/rtc_process_test.py)用通用 UDP 对端，四流共用同一视频 SSRC，音频也共用另一 SSRC。每个包带可区分的信息，接收者须按字节相等，且检查不得多发给其他地址。保持原有 RTP/RTCP 转发路径与限额。NACK 由接收客户端生成，缺包缓存、补发和播放处理在端侧。这里没有引入房间、席号、编解码、混音或下游源码依赖。

`mode hold-video up 800` 只把 B 上行 PT96 暂存至阶段起点后 800 ms，音频、反向报文和控制直通。可改成 `down`，时长为 1～1000 ms。代理复用 1024 包上限，按单调时钟放行，计数 `delayed` 与 `forwarded` 可以指向同一包。`resume_ms` 是计划放行时刻。旧队列在手动切换时清空，记到 `dropped_transition`。计数范围仅含工具进程实际观察到的 UDP 数据报。

## 升级和运行边界

- 先排空旧授权，再升级服务，随后更新控制客户端。旧票没有分组，不支持按组追溯。回退也须先结束相关会话并排空授权。未在真实环境部署或切换。
- [控制接口](../src/access/control.cpp)仍需回环和原有控制鉴权。`POST /control/v1/grants` 可选 `scope`，取 1～128 个字符，只允许英文字母、数字与 `_.:-`，已登记的票不能改组。`POST /control/v1/grants/revoke-group` 只收一个非空的精确 `scope`，无通配符。响应 `revoked` 是新标记数，`closed` 是已投递关闭数。连接释放须再观察端点计数。
- `GET /control/v1/grants/stats` 可按同一字段筛选，省略时返回总数。`active`、`revoked`、`expired` 分开统计，`rtc_endpoints` 按仍关联的 RTC 地址计数。撤销记录保留至到期清扫，以拒绝重放。按组撤权和统计持原授权锁扫描当前记录，不适合作为逐包查询。
- [主程序](../src/main.cpp)在创建 RTC 工作者之前屏蔽停机信号，交由事件循环的 `signalfd` 消费。启用 RTC 和鉴权的源站才会检查停播分片，检查间隔至少 200 ms。仅在存在明确撤销的分组发布、无仍有效的同键发布或观看且没有同键未分组发布记录时，才允许回收。单纯过期不等价于显式撤权。
- HLS 先在锁内收集已停止流键与代次，在锁外判断权限，重新持锁核实代次仍相同且未重开。移除窗口、宽限分片及复用器持有的存储，保留序号和不连续状态。已有只读下载引用可继续使用。该优化控制已停播大块媒体的保留量，未证明无限场次的内存常数上界。

## AC-8 独立全量回归

证据根 `E:\Cache\TestResults\StreamRelay\c46-20261227`。Windows 11 26300、Ryzen 7 9700X、8 核 16 线程。WSL2 内核 `6.18.33.2-microsoft-standard-WSL2`，Ubuntu 24.04.4 LTS 可见 16 个逻辑处理器和 15910556 KiB，CMake 3.28.3，Python 3.12.3，GTest 1.17.0。每个预设独立构建，7 组 Python 脚本内合计 59 个测试，已计入对应 CTest 项，不重复累加。

| 预设 | 编译器和关键标志 | CTest | 秒 | 日志 |
| --- | --- | ---: | ---: | --- |
| Debug | GCC 13.3.0，`-g` | 110/110 | 60.14 | `ac8-debug-6.log` |
| Release | GCC 13.3.0，`-O3 -DNDEBUG` | 110/110 | 64.82 | `ac8-release-6.log` |
| ASan/UBSan | Clang 18.1.3，`-fsanitize=address,undefined` | 110/110 | 68.63 | `ac8-asan-ubsan-6.log` |
| TSan | Clang 18.1.3，`-fsanitize=thread` | 110/110 | 63.15 | `ac8-tsan-6.log` |

两个插桩预设均带 `-fno-omit-frame-pointer -fno-sanitize-recover=all`。上述四份记录均核对测试数、插桩和子脚本摘要，未见跳过或 sanitizer 报错。该结论仅覆盖以上 C++17 服务及其测试。OpenSpec 结构校验独立于运行结果。

### 隔离偏差及复测

首次 Debug 全套 `ac8-debug-1.log` 漏掉网络命名空间隔离。既有监听和回源用例在 WSL 短暂绑定通配和非回环动态地址，偏离本次仅回环要求。没有配置端口转发或部署，测试进程已退出，未验证当时的外部可达性。该轮不计入上表。第二轮在隔离环境发现回环控制请求继承环境代理而报错，见 `ac8-debug-2.log`。已对 RTC 进程测试关闭环境代理。

上表全部重跑于临时用户、网络命名空间内，只有回环及无外部连接的 dummy 接口，没有默认路由。校验 `198.51.100.10` 由 `local dev lo` 处理，保持原监听地址覆盖和全部断言。单独复核 5 个监听、4 个回源和 8 个 RTC 用例，见 `ac8-namespace-1.log` 与 `ac8-namespace-2.log`。

### 复跑

在 WSL 的 StreamRelay 根目录执行以下命令。需要本机已安装的 GTest、编译器和可用的非特权命名空间。网络隔离创建失败时命令会退出，不在宿主网络上运行跨地址用例。

```bash
set -e
export CACHE_ROOT=/mnt/e/Cache
for p in debug release asan-ubsan tsan; do
  cmake --preset "$p"
  cmake --build --preset "$p" --parallel 6
  dir="$CACHE_ROOT/Build/StreamRelay/$p"
  grep -E "CMAKE_BUILD_TYPE:|CMAKE_CXX_COMPILER:|STREAMRELAY_SANITIZER:" "$dir/CMakeCache.txt"
  grep "^CXX_FLAGS " "$dir/CMakeFiles/streamrelay.dir/flags.make"
  unshare -Urn bash -ec '
    ip link set lo up
    ip link add rtc-test type dummy
    ip address add 198.51.100.10/32 dev rtc-test
    ip link set rtc-test up
    ip -brief addr
    ip route get 198.51.100.10 | grep "local 198.51.100.10 dev lo"
    test -z "$(ip route show default)"
    ctest --preset "$1" --no-tests=error --output-on-failure
  ' _ "$p"
  f="$dir/Testing/Temporary/LastTest.log"
  grep -E "^(Ran |OK$)" "$f"
  if grep -Eq "skipped=|^SKIP|WARNING: ThreadSanitizer|runtime error:|ERROR: AddressSanitizer" "$f"; then
    exit 3
  fi
done
```

仅复查多流与损伤工具时可用下列回环命令。每次都创建新进程与临时端口。

```bash
export CACHE_ROOT=/mnt/e/Cache
bin="$CACHE_ROOT/Build/StreamRelay/debug/streamrelay"
python3 -I -B tests/rtc_process_test.py "$bin" -v RtcProcessTest.test_exact_group_recovery_ac2 RtcProcessTest.test_four_streams_shared_ssrc_ac3
python3 -I -B tests/rtc_impairment_test.py tools/rtc_impairment.py -v
python3 -I -B tests/access_process_test.py "$bin" -v AccessProcess.test_scoped_stream_release_ac7 AccessProcess.test_shutdown_with_rtc_worker_ac7
```

另在 StreamRelay 根目录的 PowerShell 7 检查活动规格。

```powershell
. E:\env.ps1
$env:OPENSPEC_TELEMETRY = '0'
& .\.agents\node_modules\.bin\openspec.cmd validate --all --strict
```

## 与 LiveMesh 的联合验证

### 当前构建的联合复验

[本机报表与合成图](file:///E:/Cache/TestResults/live-mesh/rtc-review-e4o16av9/index.html) · [操作、三分钟演示和复跑](../../live-mesh/docs/rtc-conference.md) · [逐路数据与排障](../../live-mesh/docs/rtc-conference-report.md)

使用 LiveMesh `9cc7ae27563bda5dc00fba1512c499aa1766030b` 与上述 StreamRelay 的本地差异。两个仓库分别构建。Go 控制面通过回环 HTTP 申请和撤销权限，Windows C++20 进程直接接入 WSL 的 Debug 转发器。A 保持 RTMP，A 至 D 各发一路 RTC 并订阅其他三人。E 只看 A 的 HTTP-FLV。端侧采用 640×360、30 fps 的 H.264 具名合成图与 48 kHz 双声道 AAC，不使用物理设备。

当前 StreamRelay 构建输入为 [ac8-source-inputs-6.json](file:///E:/Cache/TestResults/StreamRelay/c46-20261227/ac8-source-inputs-6.json)，配套 LiveMesh 为 [ac8-source-inputs-7.json](file:///E:/Cache/TestResults/live-mesh/c46-20261227/ac8-source-inputs-7.json)。当前复验已包含工具修正，客户端增加了音频线程调度。测试未启用真实设备。

| 本机组合 | 完整媒体组 | 16 场关播组 | 暂存 800 ms 上行收/发 | 延后/套接字丢弃 | A/C/D 恢复上界 ms |
| --- | --- | --- | --- | --- | --- |
| 常规 | [ac8-rtc-7](file:///E:/Cache/TestResults/live-mesh/c46-20261227/ac8-rtc-7.log) 29/29，823.381 秒 | [ac8-soak-7](file:///E:/Cache/TestResults/live-mesh/c46-20261227/ac8-soak-7.log) 1/1，205.642 秒 | 1019/1019 | 0/0 | 155/149/150 |
| 下游 Go 测试进程竞态检查 | [ac8-rtc-race-7](file:///E:/Cache/TestResults/live-mesh/c46-20261227/ac8-rtc-race-7.log) 29/29，892.832 秒 | [ac8-soak-race-7](file:///E:/Cache/TestResults/live-mesh/c46-20261227/ac8-soak-race-7.log) 1/1，216.248 秒 | 1020/1020 | 0/0 | 49/36/22 |

- 两组只代理 B 的发布，实际占用 1/8 路。上、下行映射失败与套接字丢弃均为 0。15 个阶段中的其他九路订阅持续双轨推进。这里的竞态检查不包括 Linux 服务或 Windows 客户端，独立服务检查见本页四预设。
- 常规组无损 12 路各 30030～31044 ms，分别为 29.96～30.00 fps，绝对音画偏移 P95 为 39～41 ms，共 10990 个样本。端侧完整演示中 E 同一 HTTP-FLV 连接有 11 次双轨增长报告，视频 86→685 帧，音频累计 1075 块，重连 0 次。
- 单包上行收到/转出 1029/1028，B 收到 2 次 NACK，发送 2 次补发，三端按时修复数为 1/1/1。5% 丢包阶段实际丢 127，抖动延迟 3322，切换丢 6。726 kbps 限带队满丢 415，进入阶段 B 的最长视频间隙 2377 ms。双向短断丢 262/1，恢复上界 189/190/185 ms。这些是局部损伤和端侧观测，不代表转发器内部的链路延迟。
- 常规组 16 场关播后 Relay RSS 首末 7920→9156 KiB，空闲 fd 16，线程 5。再静置十秒 RSS 9156 KiB。两套十六场在末次静置均为总活动授权 0、RTC 端点 0、撤销保留 448。这段观测没有等到 448 个保留条目逐个到期。独立的 [短票测试](../tests/access_control_test.cpp) 另覆盖过期清扫。
- 竞态组四端无注入基线的每路偏移 P95 均为 40 ms，但有 9 条接收链路合计 36 个音频残余过期序号，最大音频间隙 359 ms。回环代理对 B 在该阶段的每个收到的包均转出，C、D 的直连订阅也有过期。同版再做两次相同参数的基线与单包复测，音、视频残余均为 0，不能据一轮端侧过期情况判断是转发器丢包。

常规 32 场扩展观测在同一组进程中复用房间，按原判据全部通过。第 32 场关播及额外静置后均为活动 0、RTC 端点 0、撤销保留 896。附加的后台内部计数组首次在第 5 场 B 重新上麦后 C→B 视频呈现计数未增长，尚未证实原因。完整复跑 32 场通过。两份原始数据分别为 [常规扩展](file:///E:/Cache/TestResults/live-mesh/rtc-metrics-3220695648/results.json)和[后台观测](file:///E:/Cache/TestResults/live-mesh/rtc-metrics-2586894955/results.json)。均使用独立构建的 Debug 上游。

### 保留的早期记录

改动前的 [常规媒体组](file:///E:/Cache/TestResults/live-mesh/c46-20261227/ac8-rtc-5.log) 28/28 与 [16 场复用](file:///E:/Cache/TestResults/live-mesh/c46-20261227/ac8-soak-5.log) 通过。随后附加竞态复测发现工具发送丢包，保留为失败。以下发送背压案例分析该问题。早期组不作为当前版本的通过证据。

### 版本复查

本仓相对 HEAD 的构建前差异含 13 个非文档文件，汇总指纹 `8c6d7b21a3b9c70d336286b2e2a0729715ca4692a5960af43d186f9b8a8f15f1`。查看[构建前清单](file:///E:/Cache/TestResults/StreamRelay/c46-20261227/ac8-source-inputs-6.json)与[交付清单](file:///E:/Cache/TestResults/StreamRelay/c46-20261227/ac8-files-final.json)可逐项核对路径、状态、字节数与 SHA-256。开发文档和活动规格另列在清单中。工作保留在本地，未提交、推送、部署或归档。

### AC-7 发送背压复现

前一轮附加的五端测试 `ac8-rtc-race-5` 在 800 ms 视频暂存放行时，代理收到上行 968 包，只转出 953 包，套接字丢弃 15 包。尽管播放恢复达标，该轮保留为失败。旧工具未分出具体错误码。WSL 下单独用原放行代码复现了非阻塞发送遭遇 EAGAIN。以下两组直接给队列输入每批 170 个 1200 字节的合成 PT96 数据报，使用 127.0.0.1 的真实 UDP 对端，只记录统计。

| 实际发送缓冲 | 批数 | 修改前收到 / 输入 | 原套接字丢弃 | 修改后收到 / 输入 | 延后次数 | 复测套接字丢弃 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 212992 字节 | 8 | 1155 / 1360 | 205 | 1360 / 1360 | 8 | 0 |
| 65536 字节 | 4 | 274 / 680 | 406 | 680 / 680 | 20 | 0 |

对照为 `ac8-burst-live-red.log` 和 `ac8-burst-live-1.log`，修复后 2040 个包按序收到。外置复现命令为 `python3 -I -B /mnt/e/Cache/Temp/StreamRelay/rtc-proxy-20261227/proxy_burst.py`，在 WSL 工程根目录设置 CACHE_ROOT 后执行。此脚本只建回环套接字。独立网络命名空间与 WSL 宿主回环的短时发送行为不同，不能保证仅靠真实突发复现。在仓库的 `HeldBurstTest` 里另用可控时钟和异常确定性覆盖。

工具仅对 `hold-video` 已到期的队首遇 EAGAIN 或 EWOULDBLOCK 进行重试。事件循环在约 1 ms 后重试，整批从第一次受阻起共享 20 ms 预算。原计划放行时刻不变。新视频按序入队，音频、反向和控制不等待。其他损伤模式不新增重试。不可恢复错误和预算耗尽继续计 `dropped_socket`，阶段切换按 `dropped_transition` 计。每个方向另报 `socket_deferrals`（暂不可写后的延后次数）与 `last_socket_errno`（最近一次发送失败的 errno，无错误为 0）。延后次数不计入转出或丢弃。

五端原时限连续三次复验 `ac8-backlog-race1-6` 至 `ac8-backlog-race3-6` 通过。第三次上行实际发生 1 次延后，错误码 11。收到 1037、转出 1037、套接字丢弃 0。A、C、D 恢复连续播放起点上界分别为 83、76、47 ms。
