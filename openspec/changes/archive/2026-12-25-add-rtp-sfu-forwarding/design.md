# Design: 最小 RTP/SFU 转发（StreamRelay）

## 入口与鉴权

- UDP socket 仅绑定 `options.listen_address` 与 `--rtc-port`。每个新 `(ip, port)` 必须先发送 `HELLO <stream_key> <token>\n` 控制数据报；`RtcServer` 解析后调用 `GrantStore::authorize(token, stream_key, purpose, ctx)`，其中 `ctx.connection_id` 是内部会话号，`ctx.post_task` 把「清除会话」任务投递回 RTC 线程执行。
- `purpose` 由 `HELLO` 配套的 `ROLE publish|listen` 字段决定，映射为 `Purpose::kRtcPublish` / `Purpose::kRtcListen`；`Token` 与 `StreamKey` 一起绑定，与既有 `Authorize` 逻辑一致。
- 成功时登记会话并回复 `HELLO_OK <generation>\n`；失败时回复 `HELLO_DENIED\n`（不发票据原因与文本）。会话建立后仅接受合法 RTP 包；来自未授权端点的数据报直接丢弃。
- 撤销/过期由 `GrantStore::close_connections_locked` 调用 `post_task`，在 RTC 线程安全移除会话，并停止向该端点扇出；发送端和接收端互不阻塞。

## 数据面

- 单一 RTC 线程 + 非阻塞 UDP socket + `poll`，避免多线程竞争会话表；`sendto` 返回 `EAGAIN` 时按有界策略丢弃该订阅端当前包并计入 `dropped`，不阻塞发布者。
- `RtpPacket` 校验 RFC 3550 固定头（版本 2、CSRC 长度、扩展长度、padding 长度与总长度一致），按 payload type 接受 96/97；不重组分片、不改动序列/时间戳/SSRC，直接把原始字节扇出给同 `stream_key` 的已授权订阅端。
- 发布端首个合法 RTP 包使 `stream_key` 代次递增并标记 `receiving=true`；发布端撤销或空闲超时则结束代次、清空该键订阅端活动状态（订阅端会话保留但收不到包，直到自身撤销或超时）。

## 控制接口

- `ControlServer` 新增 `RtcStateQuery`，`GET /control/v1/rtc/sessions?stream_key=...` 返回 `{"ok":true,"publishers":n,"subscribers":m,"receiving":bool,"generation":g,"rtp_packets":p,"dropped":d}`。
- `RtcStateQuery` 由 `RtcServer` 提供，读取其线程安全统计快照；`ControlServer` 的既有表单、token 与方法校验逻辑保持不变。

## 生命周期

- `serve()` 在启动 TCP workers 之前创建 `RtcServer` 并绑定 UDP 端口，失败即抛出非零退出；`ControlServer` 注入 `grants` 与 `rtc_state`；停机时先停 `RtcServer`（移除所有会话并关闭 socket）再停其他组件。
