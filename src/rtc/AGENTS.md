# AGENTS.md (`src/rtc/`)

实现 StreamRelay 可选的最小 RTP/SFU 转发器（`--rtc-port`）。

## 目录与文件说明

| 名称 | 类型 | 作用说明 |
| :--- | :--- | :--- |
| `rtp_packet.hpp` | 文件 | RFC 3550 固定头视图 `RtpPacket` 与 `parse_rtp_packet` 声明，限定 PT 96（H.264）与 PT 97（AAC） |
| `rtp_packet.cpp` | 文件 | 固定头、CSRC、扩展、padding 的严格边界校验；不重组分片、不修改负载 |
| `rtc_server.hpp` | 文件 | `RtcConfig`、`RtcState` 与 `RtcServer` 声明 |
| `rtc_server.cpp` | 文件 | 单 UDP socket + 专用线程的 `HELLO` 鉴权、会话表、同流键扇出、空闲超时与票据撤销清理 |

## 模块约束

- `RtcServer::handle_hello` 解析 `HELLO <stream_key> <token> publish|listen\n` 后调用 `GrantStore::authorize`（`kRtcPublish` / `kRtcListen`），只接受合法票据；失败仅回复 `HELLO_DENIED`，不打印票据或令牌。
- 票据撤销/过期由 `GrantStore` 在持锁状态下调用登记时保存的 `post_task`；回调只移除本线程会话，禁止回调 `GrantStore`（避免重入死锁）。
- 会话表、流统计与待发状态由 `state_mutex_` 保护；不持有该锁调用 `GrantStore`，也不持有 `GrantStore` 锁调用 `GrantStore`。
- 收到发布端合法 RTP 后才更新 `rtp_packets` 与 `receiving`；仅向同 `stream_key` 的已授权订阅端原样转发，不复制/改写 RTP 负载。订阅端发送失败按 `EAGAIN` 丢弃计数，不阻塞发布者。
- 仅支持 IPv4 UDP；`max_datagram_bytes`（默认 1500）与 `max_endpoints`（默认 4096）为硬上限。
