# Spec Delta: media-access-control

## Purpose

扩展媒体访问控制：新增回源专用 `relay` 票据用途、`X-Relay-Token` 回源头校验与用途隔离，保证鉴权 Origin 能安全向持凭据的 Edge 供流。

## MODIFIED Requirements

### Requirement: 可选媒体鉴权模式与Ticket登记

StreamRelay SHALL 支持通过 `--control-port <port>` 与 `--control-token <value>`（或 `STREAMRELAY_CONTROL_TOKEN` 环境变量）开启媒体鉴权；只提供其中一项 MUST 以配置错误非零退出。未开启时所有发布与播放入口保持已有行为。开启后，控制接口仅监听回环地址，要求 `X-Control-Token` 匹配，并支持按规范化流键字符串（`<vhost>/<app>/<stream>`）登记、撤销不透明票据与查询流状态。票据用途（`purpose`）包含 `publish`（RTMP 推流）、`watch`（HTTP-FLV 与 HLS 观众播放）和 `relay`（Edge 回源 HTTP-FLV 拉流）；三种用途 MUST 严格隔离，不可相互替代。

#### Scenario: AC-07 控制接口鉴权、幂等与畸形输入
- **GIVEN** 鉴权模式已开启
- **WHEN** 不带或带错误 `X-Control-Token` 调用控制接口；以畸形字段、超限正文、未知路径、错误方法或非法 `purpose`（如 `admin`、`RELAY`、空值）调用；重复登记同一票据（含用途相同/不同）、重复撤销同一票据及撤销未知票据
- **THEN** 鉴权失败返回 `403`，畸形、非法 `purpose` 或超限返回 `400`（用途为 `publish`/`watch`/`relay` 的合法登记返回 `200`），方法不符返回 `405`；合法重复登记（同流键、同用途、同票据）与重复撤销均返回 `{"ok":true}`，撤销未知票据返回 `closed=0`
- **AND** 控制接口仅绑定回环地址，错误请求不影响现有流与连接

#### Scenario: AC-01 未授权访问被拒绝且不产生流

- **GIVEN** 服务以 `--control-port 1985 --control-token ctl-secret` 启动并完成票据登记
- **WHEN** 分别以缺失票据、伪造票据、错用途票据（`publish` 用于播放）、错流键票据、已过期票据发起 RTMP `publish` 与 HTTP-FLV/HLS 播放请求
- **THEN** RTMP 收到 `NetStream.Publish.Unauthorized` 错误状态并关闭连接，HTTP 收到 `403 Forbidden` 并关闭连接
- **AND** `PublishRegistry` 无新增发布者，`StreamHub` 订阅者数为 0，日志与错误输出不含票据文本

#### Scenario: AC-08 未启用鉴权时既有行为不变

- **GIVEN** 服务以原有参数启动且未提供 `--control-port` 与 `--control-token`
- **WHEN** 使用 OBS/VLC 或既有自动化测试完成 RTMP 发布与 HTTP-FLV/HLS 播放
- **THEN** 请求无需票据即可成功，控制接口不监听，既有进程与播放行为保持不变

## ADDED Requirements

### Requirement: 回源票据用途隔离与 X-Relay-Token 入口校验

StreamRelay SHALL 在 HTTP-FLV 播放入口支持通过 `X-Relay-Token` 请求头校验 `Purpose::kRelay` 票据，并保证 `relay`、`watch`、`publish` 三种票据用途不可跨用。携带 `X-Relay-Token` 的回源连接须与票据绑定、参与撤销与到期关闭，票据与请求内容不得写入日志。

#### Scenario: AC-10 relay 票据仅能通过 X-Relay-Token 播放 HTTP-FLV
- **GIVEN** Origin 以鉴权模式启动且目标流 `__defaultVhost__/live/demo` 正在发布并已有配置与 IDR
- **WHEN** 在 Origin 控制接口为 `__defaultVhost__/live/demo` 登记有效 `relay` 票据 `R` 与另一流键 `__defaultVhost__/live/other` 的 `relay` 票据 `R_other`
- **AND** 客户端分别发起：请求头 `X-Relay-Token: R` 请求 `/live/demo.flv`；`?token=R` 请求 `/live/demo.flv`；`?token=R` 请求 `/live/demo.m3u8`；`X-Relay-Token: R` 请求 `/live/demo.m3u8`；`X-Relay-Token: R` 用 RTMP 之外方式或 `R` 作为 `publish` 票据推流；`X-Relay-Token: R_other` 请求 `/live/demo.flv`；不带任何票据请求 `/live/demo.flv`
- **THEN** 仅第一种 `X-Relay-Token: R` 请求 `/live/demo.flv` 返回 `200 OK` 并持续收到可解码 FLV 数据
- **AND** 其余请求分别得到 HTTP `403 Forbidden`（HLS 缺有效 watch 票据为 `403`）或 RTMP `NetStream.Publish.Unauthorized`，`subscribers` 统计不包含被拒绝的请求，标准输出与标准错误均不含 `R` 或 `R_other` 原文

#### Scenario: AC-11 watch 票据不能冒充回源凭据且歧义双凭据被拒
- **GIVEN** Origin 开启媒体鉴权，已登记流 `__defaultVhost__/live/demo` 的有效 `watch` 票据 `W` 与有效 `relay` 票据 `R`，流正在发布
- **WHEN** 客户端使用 `X-Relay-Token: W` 请求 `/live/demo.flv`；同时携带 `?token=W` 与 `X-Relay-Token: R` 请求 `/live/demo.flv`；发送包含两个不同 `X-Relay-Token` 头的请求
- **THEN** 三者均被拒绝（前者 `403 Forbidden`，后两者 `400 Bad Request`）并关闭连接，不加入订阅者表、不触发任何回源，原有持 `W` 或 `R` 的合法连接不受影响

#### Scenario: AC-12 撤销或到期 relay 票据只断开对应回源连接
- **GIVEN** 同一 Origin 上 `relay` 票据 `R1` 被某回源客户端使用正在拉流（或两个客户端共用 `R1` 拉流、另一客户端用 `R2` 拉同一流或另一流），Origin 上另有普通 `watch` 票据观众在播放
- **WHEN** 控制接口撤销 `R1`；随后用 `R1` 再次携带 `X-Relay-Token` 请求播放；最后登记短有效期 `relay` 票据 `R3` 并等待其过期扫描
- **THEN** 使用 `R1` 的活动连接全部被关闭，再次请求返回 `403`，重复撤销 `R1` 返回 `closed=0`；使用 `R2` 的回源与 `watch` 观众持续播放不受影响；`R3` 到期后新请求返回 `403` 且其活动连接被关闭
