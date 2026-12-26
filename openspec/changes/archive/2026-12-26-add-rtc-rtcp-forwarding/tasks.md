## 1. 规格与基线

- [x] 1.1 在 StreamRelay 根目录严格校验本变更，核对 LiveMesh C4.3 公开报文及资源约束。
- [x] 1.2 两仓集中确认 AC-RTC-14～17、AC-161～168 及验证范围，记录确认时间。

## 2. 逐项实施（每项先记录失败测试和原因，再最小实现、重构、复跑）

- [x] 2.1 AC-RTC-14：先以独立手写样本覆盖截断、格式、边界，再实现解析及复用，复跑 RTP 样本。
- [x] 2.2 AC-RTC-15：先验证 SR 分发和反馈路由缺失，再实现当前流、方向和 SSRC 约束，核对多流、错误方向、原包重发及计数。
- [x] 2.3 AC-RTC-16：先测限速边界和失效竞态，再加控制报文配额与生命周期清理，复跑接管、空闲、到期与撤销。
- [x] 2.4 AC-RTC-17：先验证通用对端 UDP 路径，逐项测试回环工具的隔离、损伤、统计和清理后实现，纳入 CTest。

## 3. 验证与交付

- [x] 3.1 AC-RTC-17：WSL 在本仓根目录设置 `export CACHE_ROOT=/mnt/e/Cache`，各 `p=debug/release/asan-ubsan/tsan` 运行 `cmake --preset "$p"`、`cmake --build --preset "$p" --parallel 4`、`ctest --preset "$p" --output-on-failure`。核对发现数量、实际插桩、独立进程证据和已知失败。
- [x] 3.2 独立验证后，另记 LiveMesh C4.3 AC-167 联调版本、覆盖、失败和未测条件。
- [x] 3.3 同步接入文档、架构、路线图与索引，自审改动、校验引用及严格校验，不在技术验证阶段归档。

## 验收记录

**Accepted（2026-12-26）**：开发者明确验收 C4.3 双仓变更。StreamRelay AC-RTC-14～AC-RTC-17 的验收基于下列独立验证与联合回环；设备与真实局域网仍未测。已同步[现行规格](../../../specs/rtp-sfu-forwarding/spec.md)。

## 验证记录

2026-12-26：基线 `c68c8f3`，工作树原先干净。两仓严格校验及 `status`（4/4）通过后，开发者已集中确认以上编号和设计；此处只记录技术验证，不单独作为验收依据。

### StreamRelay 独立证据

- `RtcpPacketTest.IndependentSamplesAndBoundsAC14` 以手写字节验证类型、精确长度、格式和边界；`rtc_process_test.py::test_rtcp_routing_ac14_ac15` 用通用 UDP 对端和真实进程分开验证原 RTP 以及四种 RTCP 路由，不依赖 LiveMesh。
- `RtcServerTest.RtcpRateLimitsAndTakeoverAC16` 用可控时钟验证按端点与按流限速、PLI 合并，及换代、撤权清理。旧发布端撤权后，测试观察到反馈限速计数仍为 1（预期归零），即发布代次的状态被残留；发布者撤销和接管统一清代次状态后回归。保留并发撤权、超时、多流相同 SSRC、RTP 扇出及媒体计数验证。
- WSL 设置 `CACHE_ROOT=/mnt/e/Cache` 后，按 3.1 对四个预设配置、构建、执行 CTest。`c43-final-Q0SPjI/{debug,release,asan-ubsan,tsan}.log`（相对 `E:\Cache\TestResults\StreamRelay`）均 **108/108 通过**，均含实际进程 `rtc_process_lifecycle` 与回环工具 `rtc_impairment` 测试。核对 `streamrelay_rtc` 编译参数中的 `-fsanitize=address,undefined` / `-fsanitize=thread`，分别启用 ASan/UBSan、TSan，不以预设名字代替插桩核对。工具单独运行 12/12 通过。

### LiveMesh 联合证据（不计作本仓独立）

- LiveMesh `9a23949` + 本次工作树、StreamRelay `c68c8f3` + 本次工作树。LiveMesh 的 `scripts/itest.ps1 -Tags rtc_it -VerboseGo` 真实 Go 控制面、两 Windows 客户端、WSL StreamRelay、仅 IPv4 回环的损伤工具。联合整包 386.197 s 通过，AC-167 12/12，含原 AC-158 直连及撤权回归；完整证据见 LiveMesh C4.3 归档的验证记录和 `E:\Cache\TestResults\live-mesh\c43-20261226-222002\rtc-it-final-evidence.log`。
- 上/下行各丢一包均实见 1 NACK、发布端原包补发和播放期限内修复；下行丢 60 个视频包出现 PLI 并确认新 IDR。正常稳定期偏移 P95 40 ms，最终双向短断 1 s 的恢复上界 326 ms。三档丢包、三档抖动和限带/释放均通过原断言，不承诺高损伤下无卡顿。
- 首次限带联调曾暴露端侧 PCM 积压和编码器热更后实发未降低：修复在 LiveMesh，未扩大 StreamRelay 的转发职责或放宽门槛。回环使用虚拟音频时钟、合成源和无头渲染；真实局域网、设备、实际听看未测，见两仓 README 验证说明。
