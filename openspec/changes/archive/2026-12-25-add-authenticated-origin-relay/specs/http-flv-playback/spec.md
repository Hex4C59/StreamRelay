# Spec Delta: http-flv-playback

## Purpose

补充 HTTP-FLV 冷流等待期间收到流结束时的响应格式约束：未发出 `200 OK` 响应头前结束订阅必须返回完整 HTTP 状态行与头部，禁止裸发 Chunked 终止块。

## ADDED Requirements

### Requirement: 冷流未就绪即结束的 HTTP 响应完整性

当 HTTP-FLV 会话处于冷流非阻塞等待（尚未向客户端发送 `HTTP/1.1 200 OK` 响应头）且订阅因流结束/代次切换触发 `on_end` 被终止时，会话 SHALL 发送完整的 `503 Service Unavailable` HTTP 响应（含状态行、`\r\n\r\n` 头结束与正文）后干净关闭，不得发送缺少 HTTP 响应头的裸 `0\r\n\r\n`。已发出 `200 OK` 并进入媒体发送阶段的连接仍按原契约在流结束时发送 `0\r\n\r\n` 终止块并关闭。

#### Scenario: AC-13 冷流等待中被流结束打断时返回合法 503 响应
- **GIVEN** 一路已 `on_publish_start` 但尚无配置/IDR 的流，HTTP-FLV 客户端 A 正在冷流等待；另有一路已发送 `200 OK` 与 FLV 头、正在持续收流的热流观众 B
- **WHEN** 流 A 在就绪前触发停流（`on_publish_stop` 或新代次替换），热流 B 所属流随后也正常断流
- **THEN** 客户端 A 收到的响应首行以 `HTTP/1.1 503 Service Unavailable` 开头，包含完整 `\r\n\r\n` 与响应体后关闭连接，不以 `0\r\n\r\n` 开头
- **AND** 客户端 B 收到 `0\r\n\r\n` Chunked 终止块后干净关闭，不出现 `503` 状态行
