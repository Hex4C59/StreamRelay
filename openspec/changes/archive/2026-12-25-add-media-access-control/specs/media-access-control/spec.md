# Spec Delta: media-access-control

## Purpose

定义 StreamRelay 可选媒体访问控制模式（`--control-port` / `--control-token`）下不透明票据登记与校验、真实流状态查询、RTMP 与 HTTP-FLV/HLS 入口鉴权、按票据主动断流与到期失效以及凭据脱敏的行为契约（`AC-01`–`AC-09`）。

## ADDED Requirements

### Requirement: 可选媒体鉴权模式与Ticket登记

StreamRelay SHALL 支持通过 `--control-port <port>` 与 `--control-token <value>`（或 `STREAMRELAY_CONTROL_TOKEN` 环境变量）开启媒体鉴权；只提供其中一项 MUST 以配置错误非零退出。未开启时所有发布与播放入口保持已有行为。开启后，控制接口仅监听回环地址，要求 `X-Control-Token` 匹配，并支持按规范化流键字符串（`<vhost>/<app>/<stream>`）登记、撤销不透明票据与查询流状态。

#### Scenario: AC-01 未授权访问被拒绝且不产生流

- **GIVEN** 服务以 `--control-port 1985 --control-token ctl-secret` 启动并完成票据登记
- **WHEN** 分别以缺失票据、伪造票据、错用途票据（`publish` 用于播放）、错流键票据、已过期票据发起 RTMP `publish` 与 HTTP-FLV/HLS 播放请求
- **THEN** RTMP 收到 `NetStream.Publish.Unauthorized` 错误状态并关闭连接，HTTP 收到 `403 Forbidden` 并关闭连接
- **AND** `PublishRegistry` 无新增发布者，`StreamHub` 订阅者数为 0，日志与错误输出不含票据文本

#### Scenario: AC-07 控制接口鉴权、幂等与畸形输入

- **GIVEN** 鉴权模式已开启
- **WHEN** 不带或带错误 `X-Control-Token` 调用控制接口；以畸形字段、超限正文、未知路径或错误方法调用；重复登记同一票据、重复撤销同一票据及撤销未知票据
- **THEN** 鉴权失败返回 `403`，畸形或超限返回 `400`，方法不符返回 `405`；合法重复登记与重复撤销均返回 `{"ok":true}`，撤销未知票据返回 `closed=0`
- **AND** 控制接口仅绑定回环地址，错误请求不影响现有流与连接

#### Scenario: AC-08 未启用鉴权时既有行为不变

- **GIVEN** 服务以原有参数启动且未提供 `--control-port` 与 `--control-token`
- **WHEN** 使用 OBS/VLC 或既有自动化测试完成 RTMP 发布与 HTTP-FLV/HLS 播放
- **THEN** 请求无需票据即可成功，控制接口不监听，既有进程与播放行为保持不变

### Requirement: 真实流状态查询

StreamRelay SHALL 通过 `GET /control/v1/streams?stream_key=...` 返回该流是否正在发布、发布代次、是否已就绪以及当前订阅者数；就绪仅以实际收到视频配置与 IDR 为准，不得由发布连接建立直接推断。

#### Scenario: AC-02 发布与就绪状态按真实媒体区分

- **GIVEN** 已登记目标流键的有效 `publish` 票据
- **WHEN** 客户端建立 RTMP 连接并完成 `publish`，随后推送包含视频配置与 IDR 的媒体，再主动断开
- **THEN** 发布完成但媒体尚未到达时 `publishing=true`、`ready=false`；收到配置与 IDR 后 `publishing=true`、`ready=true`、`generation` 为本次发布代次；断开后 `publishing=false`，`generation` 不再指向该次活动发布

### Requirement: 播放票据校验与按票据断流

StreamRelay SHALL 在 HTTP-FLV 与 HLS 播放列表、分片入口校验 `watch` 票据的流键、有效期与撤销状态，并支持撤销票据时关闭其全部活动连接；到期票据同样拒绝新请求并关闭活动连接。

#### Scenario: AC-03 有效观看票据可中途加入 FLV 与 HLS

- **GIVEN** 目标流已发布并就绪，已登记有效 `watch` 票据
- **WHEN** 观众分别携带票据请求 HTTP-FLV 与 HLS 播放列表及分片
- **THEN** FLV 返回 `200` 并持续收到媒体；HLS 播放列表中的分片 URL 携带同一票据，分片请求返回 `200` 且媒体可解码
- **AND** 同一票据绑定登记时的流键，换成其他流键的请求返回 `403`

#### Scenario: AC-04 撤销观看票据只断目标观众

- **GIVEN** 两名观众分别持有票据 T1、T2 并正在观看同一流
- **WHEN** 控制面撤销 T1，随后 T1 重新发起播放请求，并再次撤销 T1
- **THEN** T1 的活动连接被关闭、不再收到媒体且新请求返回 `403`；T2 持续收流不受影响；重复撤销返回 `closed=0`
- **AND** 被撤销连接对应的订阅者数及时下降

#### Scenario: AC-05 撤销发布票据释放流并结束订阅

- **GIVEN** 主播以发布票据 Tpub 正在推流，观众正在订阅该流
- **WHEN** 控制面撤销 Tpub，随后用 Tpub 或新票据尝试在同一流键重新发布
- **THEN** 主播连接被关闭、发布者释放、订阅者收到流结束（FLV Chunked 终止块），`publishing=false`
- **AND** 已撤销的 Tpub 不能重新发布；新发布票据可成功发布并获得新代次

#### Scenario: AC-06 票据到期自动失效

- **GIVEN** 已登记短有效期票据且有活动连接
- **WHEN** 经过票据到期时间后，控制扫描执行，并分别发起新请求
- **THEN** 新请求被拒绝，活动连接被关闭，流与订阅者状态同步清理

### Requirement: 全量回归与凭据脱敏

StreamRelay SHALL 在鉴权模式与非鉴权模式下均通过完整自动化测试，且所有日志、错误状态与诊断输出不得包含票据原文或控制令牌。

#### Scenario: AC-09 全量 CTest 与日志脱敏回归

- **GIVEN** Linux 构建环境已配置鉴权与原有全部测试目标
- **WHEN** 执行 CTest 全量回归并检查鉴权测试产生的标准输出与标准错误
- **THEN** 全部测试通过，输出中不包含票据文本或 `X-Control-Token` 值
