# Spec Delta: rtmp-ingest

## Purpose

修订流键虚拟主机规范化规则：IP 字面量与 `localhost` 归入 `__defaultVhost__`，域名仍保留独立 `vhost`，保证跨机推流、播放与回源流键一致。

## MODIFIED Requirements

### Requirement: 规范化流键并保证单发布者独占与代次隔离

服务 SHALL 将 `tcUrl` 或 HTTP `Host` 中的虚拟主机、应用名以及流名规范化为唯一流键：主机缺失、`localhost`（忽略大小写）或任意合法 IP 字面量（IPv4 点分十进制或 IPv6 地址）统一映射为默认虚拟主机 `__defaultVhost__`；非 IP 的域名主机小写化后作为独立 `vhost`。同时剔除 `?` 后的查询参数、`.flv`/`.m3u8`/`.ts` 后缀与多余斜杠，并拒绝空段、`..`、控制字符、重复 `Host` 头或含非法字符的 `Host` 值。同一规范化流键同时只允许一个活跃发布者，每次成功发布分配单调递增的 `stream_generation`；重复发布必须返回 `NetStream.Publish.BadName` 且不干扰原发布者；旧连接的延迟清理只能按 `(stream_key, stream_generation)` 释放自身占位。

#### Scenario: AC-10 流键规范化与非法路径拒绝
- **GIVEN** 分别构造 `rtmp://127.0.0.1:1935/live` + `test?token=abc`、`rtmp://192.168.1.20:1935/live/` + `test.flv`、`rtmp://[2001:db8::1]:1935/live` + `test`、HTTP `Host: 10.0.0.5:8080` 路径 `/live/test.flv`、`rtmp://Example.COM:1935/live` + `test`、`rtmp://example.com:1935/live` + `test`（Host 含重复头或控制字符的另测），以及含空流名、`../escape` 或控制字符的请求
- **WHEN** 规范化器解析上述输入
- **THEN** 前四种输入映射到同一规范化流键 `__defaultVhost__/live/test`，而 `example.com` 主机映射到 `example.com/live/test`（与 `__defaultVhost__/live/test` 不同）
- **AND** 空流名、路径穿越、重复 `Host` 头和非法字符全部被拒绝，不产生发布占位

#### Scenario: AC-11 同键第二个发布者被拒且原流不受影响
- **GIVEN** 发布者 A 已占用流键 `(__defaultVhost__, live, room1)` 并持续发送音视频消息
- **WHEN** 发布者 B 使用等价流键（例如 `room1?token=second`）发起 `publish`
- **THEN** 服务端向 B 返回 `onStatus`（`level = "error"`, `code = "NetStream.Publish.BadName"`）并关闭 B
- **AND** 发布者 A 的连接、流代次和音视频接收全程不受影响

#### Scenario: AC-12 断流重推与旧代次清理保护
- **GIVEN** 发布者 A 已以代次 `G1` 占用流键，随后通过断开连接或 `FCUnpublish`/`deleteStream` 结束发布
- **WHEN** 发布者 B 使用同一流键重新 `publish` 获得代次 `G2`（`G2 > G1`），随后测试向注册表注入针对 `(stream_key, G1)` 的迟到释放调用
- **THEN** 发布者 B 成功进入发布状态并持续推流
- **AND** 针对 `G1` 的迟到释放被忽略，不会移除或影响 `G2` 的发布占位
