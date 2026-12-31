# P1 HTTP-FLV 热流首帧优化验证记录

## 范围

本记录对应 OpenSpec 变更 optimize-hot-stream-startup。测试保持 M1.5
的场景 A、1280×720、30 fps、x264 CBR 2500 kbps、候选 500 ms GOP、AAC 160 kbps
48 kHz 和 HTTP-FLV 播放契约。服务端只发送最新可解码 IDR 开始的当前 GOP。

## 环境与复现入口

- 服务端目标：WSL2 Ubuntu 24.04，Linux Release，源码路径
  /mnt/e/Projects/AudioVideo/StreamRelay
- 播放探针：VLC 3.0.24、flv.js 1.6.2
- 推流客户端：OBS Studio 33.0.3 的 StreamRelay-M15 专用配置
- 合成素材：$CACHE_ROOT/Packages/StreamRelay/m15/tone_440.wav 和
  tone_880.wav
- 结果目录：$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/
- 基线程序摘要：streamrelay-before，SHA-256
  9ea586b1a4d2839a107b209e3e9bcb0879b112a87bf5d465bddf1c645a211523
- 默认端口 1935/8080 受环境残留监听影响。本轮确定性进程测试使用随机端口。
  手工回环尝试使用隔离端口 11935/18080，并在结果中标记端口偏移。

## 基线状态

已完成 Release 构建和程序摘要保存。隔离 OBS 副本能加载 A、B 画面和音频，
但当前无桌面窗口环境下启动后立即退出，未能建立真实 OBS 推流。
因此本轮没有把 VLC 或 flv.js 的真实首帧结果写成通过，也没有引用历史
1354.45 ms 作为当前前测。

真实进程的确定性起播闭环已通过。发布端发送配置、音频配置和一个 IDR
后保持暂停，HTTP-FLV 客户端立即收到 200、FLV Header 和当前 IDR，
测试不会等待发布端的下一包。

## 可复现命令

~~~~bash
export CACHE_ROOT=/mnt/e/Cache
cmake --preset release
cmake --build --preset release --parallel 4
python3 -B tests/process_test.py \
  "$CACHE_ROOT/Build/StreamRelay/release/streamrelay" \
  -v Process.test_ac_vlc_05_paused_publisher_sends_current_idr_without_waiting
~~~~

统计脚本的 P1 完整性校验使用：

~~~~bash
python -B tools/m15_report.py --p1 <vlc-jsonl> <flvjs-jsonl>
~~~~

真实播放器需要在有桌面会话的 Windows 环境重新运行 AC-07、AC-08、
AC-VLC-03 和 AC-VLC-04。未完成的组不得宣布 P1 热流目标通过。

## 2026-12-30 复测环境检查

本次按用户要求重新寻找可用桌面会话。Kettu 仅报告内置浏览器在线，桌面
Chrome 不可操控，OBS 未运行。已验证的 9 台 SSH 主机均未发现 OBS 或 VLC，
SSH 非交互环境也没有 `DISPLAY` 或 `WAYLAND_DISPLAY`。本机的 Chrome 可执行文件
存在，但桌面自动化权限不可用。内置浏览器的 `127.0.0.1:8080` 已确认属于
Strata 页面，不是 StreamRelay HTTP-FLV 端口。

在这次环境检查完成时，尚未启动 VLC/flv.js 30 次，也没有生成伪造的 P1 样本。
后续取得远端 Linux 构建机后，补做了单独标记的跨主机诊断，结果见下节。

## 2026-12-30 复测结果（跨主机诊断）

桌面会话释放后，本机仍无法运行 WSL StreamRelay。为获得真实播放器数据，
将当前 P1 源码的 `stream_hub` 和 HTTP-FLV 会话实现同步到 `10.10.16.135`，
用 GCC 13 Release 构建，并通过 SSH 隧道映射到本机 `1935` 和 `28080`。发布端
使用固定红底/440 Hz 的实时测试源维持热流。该组不是 M1.5 同机 OBS 验收，
只作为跨主机起播诊断，不能替代 AC-07。

- VLC 3.0.24，`network-caching=300`，30/30 成功，P50 `1973.045 ms`，
  P95 `1995.149 ms`，最大 `1998.493 ms`。
- flv.js 1.6.2，`stash=off`，30/30 成功，P50 `296.800 ms`，P95
  `606.200 ms`，最大 `713.700 ms`。
- 结果中 VLC 画面样本 A 为 120，440 Hz 样本为 392。flv.js 画面样本 A 为
  118，440 Hz 样本为 282，未出现 B 或未知画面。
- 原始记录保存在
  `$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/cross-host-20261230-1929/`，
  文件为 `vlc-cross-host.jsonl` 和 `flvjs-cross-host.jsonl`。两组各 30 条，
  已通过 `python -B tools/m15_report.py --p1` 完整性校验。

跨主机结果受 SSH 隧道、远端调度和非 OBS 发布端影响，VLC 与 flv.js 均未按同机
P95 目标判定。待可操控的 Windows OBS/VLC/Chrome 桌面会话可用后，仍需重跑同机
基线与候选各 30 次，并补齐 AC-VLC-03/04 的窗口对照。

## 同机复测执行清单

同机复测必须在同一台 Windows/WSL 主机完成，服务端使用本地候选 Release，OBS
使用 `StreamRelay-M15` 配置，播放器 URL 使用 `http://127.0.0.1:8080/live/demo.flv`。
开始前应确认以下命令均可用，并且 `wsl.exe --status` 不返回 `E_ACCESSDENIED`：

~~~~powershell
$env:CACHE_ROOT = 'E:\Cache'
pwsh -NoProfile -File tools/prepare_players.ps1
~~~~

在 WSL 中启动服务并等待 `READY` 后，先用 OBS 推送场景 A，再分别执行：

~~~~powershell
python -B tools/vlc_probe.py --mode first-frame --runs 30 --interval-ms 1000 `
  --sample-s 1 --caching 300 --url http://127.0.0.1:8080/live/demo.flv `
  --out "$env:CACHE_ROOT\TestResults\StreamRelay\p1-candidate-vlc.jsonl"

node tools/m15_web_server.mjs --launch --headless `
  --out "$env:CACHE_ROOT\TestResults\StreamRelay\p1-candidate-flvjs.jsonl" `
  --query "mode=first-frame&runs=30&sample_s=1&interval_ms=1000&stash=off&url=http://127.0.0.1:8080/live/demo.flv"

python -B tools/m15_report.py --p1 `
  "$env:CACHE_ROOT\TestResults\StreamRelay\p1-candidate-vlc.jsonl" `
  "$env:CACHE_ROOT\TestResults\StreamRelay\p1-candidate-flvjs.jsonl"
~~~~

只有同机 OBS、VLC、flv.js 的 30 条记录完整且两种播放器 P95 均不超过 500 ms，
才可将 AC-07 标记为通过。跨主机、合成发布端或缺少首帧回调的结果只能作为诊断。

## 2026-12-30 同机候选复测结果

WSL 权限恢复后，候选 Release 在 Ubuntu-24.04 WSL2 中监听本机 `1935/8080`，
OBS Studio 33.0.3 使用 M15 场景 A 推送 `__defaultVhost__/live/demo`。VLC 和
Chrome + flv.js 均从 Windows 同机回环地址 `127.0.0.1:8080` 建立独立连接，
两组各 30 条记录完整且全部成功出帧。

- VLC 3.0.24，`network-caching=300`：P50 `83.209 ms`，P95
  `1869.962 ms`，最大 `1888.049 ms`，30/30 成功，画面 A 90 次、440 Hz
  样本 420 次。结果为 **FAIL**，未满足 P95 ≤500 ms。
- flv.js 1.6.2，`stash=off`：P50 `11.100 ms`，P95 `117.600 ms`，最大
  `513.200 ms`，30/30 成功，画面 A 95 次、440 Hz 样本 298 次。结果为
  **PASS**。
- 原始记录保存在
  `$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/same-host-20261230-2210/`，
  文件为 `vlc-local-obs.jsonl` 和 `flvjs-local-obs.jsonl`，均已通过
  `python -B tools/m15_report.py --p1` 校验。

这组结果完成了同机 OBS、VLC、flv.js 的 AC-07 复测。P1 当前只能判定为部分达标，
VLC 的双峰首帧延迟仍是上线门禁，不能将 AC-07 或整个 OpenSpec 变更标记为通过。

## 2026-12-31 VLC 双峰根因定位

为区分服务端等待和播放器本地等待，保持同一 WSL 候选 Release、同一 OBS
`StreamRelay-M15` 场景和同一回环 URL，补采 VLC `network-caching` 对照。每组 10
次，连接间隔 1 秒，全部成功出帧：

| network-caching | P50 (ms) | P95 (ms) | <500 ms | ≥1500 ms |
|---:|---:|---:|---:|---:|
| 0 | 1819.580 | 2009.971 | 2/10 | 8/10 |
| 100 | 1102.583 | 1911.380 | 4/10 | 5/10 |
| 300 | 74.143 | 1773.405 | 6/10 | 3/10 |
| 1000 | 74.225 | 1785.416 | 6/10 | 3/10 |

同一时段用原始 HTTP socket 连接测量服务端首字节和首个媒体载荷。20/20 次
返回 `HTTP/1.1 200 OK`，首字节为 1.2–36.0 ms，首个载荷时间为 1.2–36.1 ms。
服务端已经在 VLC 显示慢样本的时间范围内交付 FLV 头和媒体数据。flv.js 同机
候选 30 次的 P95 为 117.600 ms，也没有复现约 1.8 秒的同样峰值。

现有证据把双峰等待点定位在 VLC 的 FLV demux 探测或初始缓冲阶段。`network-caching`
只改变峰值出现比例，未消除约 1.8 秒峰值，符合 VLC 对短初始突发和关键帧探测的
本地等待特征。P1 服务端首帧批处理已通过自动化快测和 HTTP 首字节测量验证，当前
没有证据表明 Worker 队列或 HTTP-FLV 发送边界仍造成这段等待。

原始对照记录位于
`$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/same-host-rootcause-20261231-1002/`，
文件为 `vlc-cache-{0,100,300,1000}.jsonl` 和 `http-first-byte.jsonl`。这些文件
用于本次诊断，未纳入上线验收样本。VLC
P95 仍超过 500 ms，AC-07 继续保持未通过。后续应单独评估 VLC 兼容策略或更新
播放器侧验收口径，不能继续扩大服务端起播改动范围来猜测修复该峰值。

## 2026-12-31 基线与候选 VLC 对照

为补齐同机基线，使用已归档的 `streamrelay-before`、同一 OBS M15 场景、同一
回环 URL 和 `network-caching=300` 运行 VLC 30 次。两版均为 30/30 成功出帧，
画面 A 为 90 次，440 Hz 为 420 次。统计复算如下：

- 基线版：P50 `72.867 ms`，P95 `1824.215 ms`，最大 `1866.327 ms`，其中
  19/30 小于 500 ms，10/30 不低于 1500 ms，1/30 落在 500–1500 ms。
- 候选版：P50 `83.209 ms`，P95 `1869.962 ms`，最大 `1888.049 ms`，其中
  18/30 小于 500 ms，11/30 不低于 1500 ms，1/30 落在 500–1500 ms。

基线和候选都保留相同的约 1.8 秒双峰，候选版没有形成可观测的 VLC P95 改善。
这组基线只覆盖 VLC，尚未替代 OpenSpec 要求的基线 flv.js、冷启动和双窗口对照。
原始基线记录位于
`$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/same-host-baseline-20261231-1012/vlc-baseline-local-obs.jsonl`。

## 2026-12-31 基线 flv.js 与播放器冷启动

同一 OBS M15 场景和回环 URL 下，基线版 flv.js 使用 `stash=off` 完成 30 次首帧
采样，30/30 成功，P50 `10.000 ms`，P95 `66.900 ms`，最大 `529.300 ms`。
画面 A 样本为 106，440 Hz 样本为 296。

冷启动对照按每次由 VLC 探针新建播放器进程执行 5 次，基线和候选都使用
`network-caching=300`：

- 基线版：5/5 成功，P50 `1465.343 ms`，范围 `1027.220–1482.407 ms`
- 候选版：5/5 成功，P50 `1462.232 ms`，范围 `494.788–1488.807 ms`

两版冷启动都落在同一约 1.5 秒等待区间，候选版没有形成稳定改善。该组完成了
播放器进程冷启动对照，未覆盖每次重启 StreamRelay 服务的冷流启动。原始记录位于
`$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/same-host-flvjs-cold-20261231-1023/`，
文件为 `flvjs-baseline-local-obs.jsonl`、`vlc-baseline-cold-5.jsonl` 和
`vlc-candidate-cold-5.jsonl`。

## 2026-12-31 StreamRelay 服务重启冷流对照

保持同一 OBS M15 推流，每轮停止并重新启动 StreamRelay，等待新的
`RTMP_PUBLISH_START` 后建立 VLC 连接。基线和候选各完成 5 轮，全部成功出帧：

- 基线版：中位数 `2254.942 ms`，范围 `2221.341–2471.903 ms`
- 候选版：中位数 `2295.409 ms`，范围 `2237.771–2497.824 ms`

两版服务重启后的冷流首帧都在约 2.2–2.5 秒区间，未观察到候选版的稳定改善。
原始记录位于
`$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/same-host-service-cold-20261231-1032/`，
文件为 `vlc-baseline-service-cold-5.jsonl` 和 `vlc-candidate-service-cold-5.jsonl`。

## 2026-12-31 双窗口 VLC 与 flv.js 对照

候选版同一 OBS 热流下分别建立 VLC 和 flv.js 播放窗口，各采样 5 次。VLC
5/5、flv.js 5/5 成功出帧：

- VLC：中位数 `81.820 ms`，范围 `70.156–1859.980 ms`
- flv.js：中位数 `12.100 ms`，范围 `11.400–112.600 ms`

VLC 仍出现一次约 1.86 秒慢峰，flv.js 保持低延迟。原始记录位于
`$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/same-host-dual-window-20261231-1037/`，
文件为 `vlc-candidate-dual-5.jsonl` 和 `flvjs-candidate-dual-5.jsonl`。

## 2026-12-31 连续播放与重连回归

候选版同一 OBS 热流下，VLC 和 flv.js 各完成 600 秒连续播放。两种播放器均保持
`ok=true`，视频帧约 17,999，`stalls=0`，播放未中途结束。连续记录中的首帧范围为
VLC `1299.922–1325.109 ms`，flv.js `120.700–140.900 ms`，最大帧间隔均低于
100 ms。

随后分别执行 10 次独立重连：

- VLC：10/10 成功，中位数 `890.481 ms`，范围 `62.618–1869.787 ms`
- flv.js：10/10 成功，中位数 `10.800 ms`，范围 `8.900–100.400 ms`

VLC 重连样本继续呈现双峰，flv.js 未出现对应的 1.8 秒峰值。原始记录位于
`$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/same-host-continuous-reconnect-20261231-0314/`，
文件为 `vlc-continuous-600s.jsonl`、`flvjs-continuous-600s.jsonl`、
`vlc-reconnect-10.jsonl` 和 `flvjs-reconnect-10.jsonl`。

## 2026-12-31 A 到 B 重推隔离

候选版和 OBS M15 启动后，A 场景的同机实播已确认。VLC 首帧 `78.633 ms`，识别
画面 A 3 次、440 Hz 14 次。flv.js 首帧 `96.400 ms`，识别画面 A 3 次、440 Hz
9 次。A 原始记录位于
`$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/same-host-republish-A-20261231-0405/`。

随后在桌面控制权释放后切换 `M15-B`，停止并重新启动 OBS 推流。同流键产生新的
发布代次，服务端日志记录 `gen=1` 停止、`gen=2` 停止和 `gen=3` 发布。B 场景新
连接确认如下：VLC 首帧 `456.129 ms`，画面 B 3 次、440 Hz 为 0、880 Hz 为 14。
flv.js 首帧 `123.999 ms`，画面 B 3 次、440 Hz 为 0、880 Hz 为 10。两种播放器的
B 连接都没有识别到旧 A 画面或 440 Hz。

服务端代次隔离由 Linux 真实进程回归
`Process.test_m22_dual_flv_hls_and_republish` 验证通过，结果为 1/1。该回归覆盖
同流键代次停止、重推以及新 FLV/HLS 连接隔离。A/B 播放原始记录位于
`$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/same-host-republish-AB-20261231-0425/`，
文件为 `vlc-A.jsonl`、`flvjs-A.jsonl`、`vlc-B.jsonl` 和 `flvjs-B.jsonl`。

## 2026-12-31 A/B 5 秒窗口字节与稳定性对照

在 A 和 B 各自完成一次重推后，使用同一 URL 建立新的连接并观察 5 秒。HTTP-FLV
分块解码后的字节和播放器窗口指标如下：

- A：HTTP 总字节 `1,708,003`，FLV 载荷 `1,703,472`，VLC 145 帧且
  `max_gap_ms=97.011`、`stalls=0`，flv.js 146 帧且 `max_gap_ms=82.500`、
  `stalls=0`
- B：HTTP 总字节 `1,695,194`，FLV 载荷 `1,692,145`，VLC 144 帧且
  `max_gap_ms=101.064`、`stalls=0`，flv.js 146 帧且 `max_gap_ms=89.400`、
  `stalls=0`

两组播放器均持续识别对应场景和音频。当前探针没有把播放器显示时间轴与发布端
实时边界关联起来，因此 `max_gap_ms` 只能作为播放稳定性代理，不能宣称为绝对的
画面落后量。A/B 的 HTTP 字节、FLV 载荷和稳定性原始记录位于
`$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/same-host-lag-bytes-20261231-0449/`，
文件为 `http-A.json`、`http-B.json`、`vlc-A-watch-5s.jsonl`、
`vlc-B-watch-5s.jsonl`、`flvjs-A-watch-5s.jsonl` 和 `flvjs-B-watch-5s.jsonl`。

## 2026-12-31 VLC 绝对落后量与上线门禁

为补齐时间轴关联，HTTP tap 解码同一 HTTP-FLV 流的 chunked body 和视频标签，保存
最新视频 DTS。VLC 探针新增 `libvlc_media_player_get_time`，记录首个和最后一个
显示帧的媒体时间。每个 5 秒窗口按
`live_edge_dts - request_edge_dts - player_media_time` 计算绝对落后量。该方法不把
`max_gap_ms` 当作画面落后量，且原始数据可由 `tools/m15_report.py` 复算。

同机候选版 `network-caching=300` 的 A/B 窗口结果如下：

- A：首帧绝对落后 `1000 ms`，窗口结束 `1730 ms`，识别画面 A 和 440 Hz。
- B：首帧绝对落后 `0 ms`，窗口结束 `857 ms`，识别画面 B 和 880 Hz。

当前 P1 上线门禁由两项共同组成。完整 30 次主测的首帧 P95 必须不高于
`500 ms`，每个绝对落后窗口的最大值也必须不高于 `500 ms`。本次 A/B 绝对落后
复测为每个场景 1 个 5 秒窗口，复算命令为
`python -B tools/m15_report.py "$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/same-host-absolute-lag-20261231-1319/p1-absolute-lag-ab.jsonl" --absolute-lag-gate`，
结果为绝对落后 P95 `1730 ms`、最大 `1730 ms`，门禁 `FAIL`。该结果与现有 VLC
30 次主测 P95 `1869.962 ms` 一致，P1 仍不能上线。它是诊断证据，不能替代完整
30 次 A/B 样本。

原始证据位于
`$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/same-host-absolute-lag-20261231-1319/`，
包括 A/B JSON、合并 JSONL、VLC JSONL 和测量说明。

## 2026-12-31 500 ms GOP 候选配置

为消除 2 秒 GOP 对中途加入的等待上界，候选发布端改用
`node tools/obs_control.mjs setup --gop-ms 500`。该命令在 30 fps 下写入 x264
`keyint=15 min-keyint=15 scenecut=0`，并将 OBS 输出 `x264opts` 写为
`keyint=15 min-keyint=15 scenecut=0`。OBS 的 `keyint_sec` 是整数秒字段，候选配置将
其设为 `1` 作为兼容回退，实际 500 ms 间隔由 x264opts 控制。
StreamRelay 仍只转发发布端已有的关键帧，不生成或插入关键帧。基线 2 秒 GOP
与候选 500 ms GOP 的播放器样本必须分目录保存，不能混入同一 P1 主测组。

候选实际启动日志已确认 x264 `keyint=15`、`min-keyint=15`、`scenecut=0`。同机
VLC 30 次首帧样本为 P50 `1273.524 ms`、P95 `1288.498 ms`，flv.js 30 次为
P50 `16.700 ms`、P95 `102.300 ms`。flv.js 通过 500 ms 首帧门禁，VLC 仍失败。
绝对落后诊断窗口的首帧约 `1033 ms`，5 秒窗口结束约 `1792 ms`，绝对落后门禁
同样失败。500 ms GOP 限制了发布端关键帧间隔，却没有消除 VLC 的本地初始等待，
P1 上线门禁继续保持未通过。

完整样本原始证据位于
`$CACHE_ROOT/TestResults/StreamRelay/p1-20261230-1558/same-host-gop500-final-20261231-0635/`，
包含 VLC/flv.js 各 30 次 JSONL、绝对落后 JSON、OBS 编码日志和复现说明。
