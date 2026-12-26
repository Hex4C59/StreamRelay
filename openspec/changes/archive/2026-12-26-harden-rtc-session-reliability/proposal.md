# Proposal: RTC 会话与撤权可靠性加固（StreamRelay）

## Why

StreamRelay 的最小 RTP/SFU 转发（`add-rtp-sfu-forwarding`）已与 LiveMesh 完成单嘉宾麦位联调，但只覆盖了单发布端、单订阅端、撤销即断的正常路径。LiveMesh C4.0 要求 RTC 在重复接入、发布端重连、并发撤销和长时间运行时保持确定的会话与撤权语义；当前 `src/rtc/rtc_server.cpp` 在这些路径上存在可复现的缺口：

- 端点查找按 `(ip, port)` 线性扫描 `endpoints_`（`rtc_server.cpp:193-201`），端点上限 4096 时每个数据报都要遍历全表；
- 同一地址重复发送相同 `HELLO` 会新建第二个端点：订阅端在 `stream.listeners` 中出现两条同地址记录导致重复扇出，发布端会顶掉旧发布端并递增代次，旧端点仍留在 `endpoints_` 继续接收 `KEEPALIVE`（`rtc_server.cpp:220-285`）；
- 同流键另一地址的发布端 `HELLO` 会静默替换旧发布端（`rtc_server.cpp:270-277`），没有明确的冲突语义，旧发布端会话不清理；
- 空闲超时通过 `grants_->revoke(token)` 撤销票据（`rtc_server.cpp:339-353`），把端点超时与票据失效混为一谈；订阅端除 RTP 外没有约定的保活报文；
- `authorize` 返回后、端点写入 `endpoints_` 前存在窗口：并发撤销调用 `post_task` 时 `remove_endpoint` 找不到尚未插入的端点，随后插入的端点已撤销却仍可转发直到空闲超时；
- `streams_` 与 `state_snapshots_` 中的流状态从不清理，长期运行随历史流键增长。

本变更加固 RTC 会话生命周期与撤权语义，是 LiveMesh C4.0 的 StreamRelay 侧工作；LiveMesh 适配器的失败票据撤权重试由对端项目独立变更交付。

## What Changes

- 端点索引改为按 `(ip, port)` 直接查找；重复 `HELLO` 同参数幂等返回 `HELLO_OK\n`，不增加会话、不改变代次、不重复扇出；同址不同参数仍 `HELLO_DENIED\n`。
- 明确同流键发布冲突：另一地址的有效 `rtc_publish` `HELLO` 接管该流，旧发布端点立即移除，代次递增、计数归零，订阅端继续接收新代次；旧票据不被撤销。
- 约定保活报文：已登记端点发送 `PING\n` 刷新活跃时间并收到 `PONG\n`，未知地址静默丢弃。空闲超时仅移除端点并 `detach` 票据，不撤销票据，可原票据重新 `HELLO`；票据过期或被撤销时端点移除且旧票据 `HELLO` 得 `HELLO_DENIED\n`。空闲移除时尽力向该地址发送一次 `TIMEOUT\n`。
- 关闭登记与撤权交错的窗口：先在状态表预占端点再调用 `authorize`，撤销返回后端点不再转发或接收；撤销/过期回调仍同步移除端点。
- 流无发布端且无订阅端时清理 `streams_` 与状态快照，代次单调递增不复用；`max_endpoints` 只统计活动端点。
- 新增 `--rtc-idle-timeout-ms`（1–3600000，默认 30000，仅随 `--rtc-port` 使用）以便部署调优与进程级测试。
- 新增单元与真实 UDP 进程测试，覆盖重复 HELLO、发布冲突、保活/空闲超时/票据失效、登记与撤权并发、多流多订阅、单端清理隔离、旧代次清理与循环长时间运行；同步 `README.md`、`ARCHITECTURE.md`、`ROADMAP.md`、`src/rtc/AGENTS.md` 与 `tools/rtc_peer.py`。

## 现状（已核对）

- `src/rtc/rtc_server.hpp/.cpp`：单 UDP socket + 专用线程，`endpoints_`（按内部 id）、`streams_`、`state_snapshots_`、`next_generation_`；`RtcConfig` 默认 `idle_timeout=30000ms`、`keepalive_interval=1000ms`、`max_datagram_bytes=1500`、`max_endpoints=4096`。
- `src/access/control.cpp`：`authorize` 在 `GrantStore` 锁内校验并追加连接（`:226-237`）；`revoke` 置 `revoked` 并在锁内同步调用 `close_connections_locked` → `post_task`（`:253-261`、`:180-191`）；`sweep_expired` 清理过期票据（`:263-277`）；`detach` 只移除单个连接。
- `src/rtc/rtc_server.cpp` 的 `post_task` 当前直接同步调用 `remove_endpoint(id)`；`handle_hello` 先调用 `authorize` 再取 `state_mutex_` 插入端点；`expire` 调用 `grants_->revoke(token)`。
- `src/main.cpp:222-231` 构造 `RtcConfig` 并创建 `RtcServer`，尚未暴露空闲超时选项；`src/net/server.cpp` 在 `READY` 行追加 `rtc.udp://`。
- `tests/rtc_test.cpp` 与 `tests/rtc_process_test.py` 覆盖现有 `AC-RTC-01`–`AC-RTC-06`；`tools/rtc_peer.py` 只做 `HELLO` 与 RTP 收发。

## 非目标

- 不引入 ICE、DTLS、SRTP、SDP、STUN/TURN，不引入 `libwebrtc`；不做 RTCP、NACK、PLI、抖动缓冲、重传或转发逻辑的媒体处理。
- 不改变 RTP 包校验、原样扇出与 `rtp_packets`/`dropped` 统计口径；不实现多实例 RTC 或票据持久化。
- 不做 RTC 容量压测；只验证有界性与循环运行不增长。
- 不修改 LiveMesh 适配器；失败票据撤权重试由 LiveMesh 变更处理。

## 受影响能力

- 修改现行规格 `openspec/specs/rtp-sfu-forwarding/spec.md` 的配置与撤销/到期要求，并新增 `AC-RTC-07`–`AC-RTC-13`。
- 对端 LiveMesh 变更负责适配器撤权重试；本变更保持 `HELLO`/`HELLO_OK`/`HELLO_DENIED`/`KEEPALIVE` 与 URL 格式兼容，仅新增 `PING`/`PONG`/`TIMEOUT` 报文与 `--rtc-idle-timeout-ms` 选项。

## 已确认事项（2026-12-26）

1. 同流键发布冲突采用「最新有效 `rtc_publish` 接管」：另一地址以有效票据 `HELLO` 后立即移除旧发布端、代次递增。
2. 接受新增 `PING\n` → `PONG\n` 与空闲超时尽力发送 `TIMEOUT\n` 的报文约定；未知地址的 `PING` 静默丢弃。
3. 新增 `--rtc-idle-timeout-ms` 启动选项（默认 30000，仅随 `--rtc-port` 使用）。

## 验收编号

- `AC-RTC-01` 可选启用与配置边界：在既有条件上增加 `--rtc-idle-timeout-ms` 取值与依赖校验（单独提供时非零退出）。
- `AC-RTC-02` 票据用途与流键隔离：保留既有拒绝行为。
- `AC-RTC-03` 真实 RTP 校验与扇出：保持不变。
- `AC-RTC-04` 撤销与票据到期断流：票据撤销或过期后端点立即移除并停止收发，旧票据 `HELLO` 得 `HELLO_DENIED\n`；空闲超时不再撤销票据（见 `AC-RTC-09`）。
- `AC-RTC-05` 状态查询与脱敏：保持不变，字段与实际会话一致。
- `AC-RTC-06` 全量回归：Linux 四套预设 CTest 全部通过。
- `AC-RTC-07` 端点索引与重复 `HELLO` 幂等：同址同参数重复 `HELLO` 不增加 `publishers`/`subscribers`、不改代次、每包只扇出一次、不额外占用 `max_endpoints`；同址不同参数仍 `HELLO_DENIED\n`。
- `AC-RTC-08` 同键发布冲突与代次接管：另一地址有效发布 `HELLO` 接管，旧发布端移除且其 RTP 被丢弃，代次递增、计数归零，订阅端继续收新代次，旧票据仍有效。
- `AC-RTC-09` 保活、空闲超时与票据失效区分：`KEEPALIVE` 周期发送；`PING`→`PONG` 刷新活跃；空闲超时移除端点并 `detach`、尽力发 `TIMEOUT`，原票据可重新 `HELLO`；票据过期/撤销后端点立即移除且旧票据被拒。
- `AC-RTC-10` 登记与撤权并发：撤销返回后该端点不再转发或接收；交错的 `HELLO` 不残留；并发撤销与登记后会话计数准确。
- `AC-RTC-11` 多流多订阅与单端清理隔离：多流键、多订阅端互不串流；共享票据的一端空闲超时不撤销票据、不影响其他端；撤销单张票据只清理对应端点。
- `AC-RTC-12` 旧代次清理与长时间运行有界：无端点流状态与快照清理、代次不复用；循环创建/替换/撤销/超时不累积端点、流或快照。
- `AC-RTC-13` 独立验收与双项目联调：StreamRelay 独立构建与真实进程测试通过；与 LiveMesh 适配器变更完成双项目联调并分别留证。
