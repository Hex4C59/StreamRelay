# AGENTS.md (`src/rtc/`)

实现 StreamRelay 可选的最小 RTP/SFU 转发器（`--rtc-port`）。

## 目录与文件说明

| 名称 | 类型 | 作用说明 |
| :--- | :--- | :--- |
| `rtp_packet.hpp` | 文件 | RFC 3550 固定头视图 `RtpPacket` 与 `parse_rtp_packet` 声明，限定 PT 96（H.264）与 PT 97（AAC） |
| `rtp_packet.cpp` | 文件 | 固定头、CSRC、扩展、padding 的严格边界校验；不重组分片、不修改负载 |
| `rtcp_packet.hpp` / `rtcp_packet.cpp` | 文件 | 单个 SR、RR、Generic NACK、PLI 的精简子集校验与路由字段读取，不保留原始数据 |
| `rtc_server.hpp` | 文件 | `RtcConfig`（含测试钩子 `after_authorize` 和反馈时钟）、`RtcState` 与 `RtcServer` 声明 |
| `rtc_server.cpp` | 文件 | 单 UDP socket + 专用线程：按 `(ip, port)` 索引端点、`HELLO` 预占鉴权与重复 HELLO 幂等、同流键发布接管、`PING`/`PONG` 与 `KEEPALIVE`/`TIMEOUT`、同流键扇出、空闲超时 `detach`、票据撤销/过期清理与空流状态回收 |

## 模块约束

- `RtcServer::handle_hello` 解析 `HELLO <stream_key> <token> publish|listen\n` 后先在状态表预占端点（`authorized=false`），再在锁外调用 `GrantStore::authorize`（`kRtcPublish` / `kRtcListen`），重新加锁复核预占仍存在后才激活；失败或已被并发撤销仅回复 `HELLO_DENIED`，不打印票据或令牌。
- 同址重复 `HELLO` 同参数幂等返回 `HELLO_OK`（不新增端点、不改代次、不重复扇出），同址不同参数返回 `HELLO_DENIED`；另一地址的有效发布 `HELLO` 接管同流键，旧发布端点移除并 `detach` 旧连接，代次递增、计数归零，旧票据不撤销。
- 票据撤销/过期由 `GrantStore` 在持锁状态下调用登记时保存的 `post_task`，回调同步调用 `remove_endpoint(id, key)`（按 id 校验）；锁顺序固定为 `GrantStore` → `state_mutex_`，RTC 线程不持有 `state_mutex_` 调用 `GrantStore`（`authorize`、`detach`、`sweep_expired`）。
- 空闲超时只移除端点、尽力发送 `TIMEOUT` 并调用 `GrantStore::detach`，不撤销票据；票据过期或撤销仍立即移除端点并使旧票据 `HELLO` 得到 `HELLO_DENIED`。`PING` 仅对已登记端点回复 `PONG`，未知地址静默丢弃。
- 会话表、流统计与状态快照由 `state_mutex_` 保护；无发布端且无订阅端的流删除 `streams_` 与快照，`generation` 全局单调不复用。`endpoint_count()`/`stream_count()` 为只读诊断计数。
- 收到发布端合法 RTP 后才更新 `rtp_packets` 与 `receiving`；仅向同 `stream_key` 的已授权订阅端原样转发，不复制/改写 RTP 负载。订阅端发送失败按 `EAGAIN` 丢弃计数，不阻塞发布者。
- RTCP 与 RTP 共用端口；仅当前发布者的已知源 SR 下行，订阅者 RR/NACK、视频 PLI 上行。端点/流按秒限额，PLI 每流间隔至少 500 ms；发布方负责原包重传，服务端不缓存媒体。
- 仅支持 IPv4 UDP；`max_datagram_bytes`（默认 1500）与 `max_endpoints`（默认 4096，仅统计活动端点）为硬上限。
