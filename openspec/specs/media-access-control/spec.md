# media-access-control Specification

## Purpose

定义 StreamRelay 可选媒体访问控制模式（`--control-port` / `--control-token`）下不透明票据登记与校验、真实流状态查询、RTMP 与 HTTP-FLV/HLS 入口鉴权、按票据主动断流与到期失效以及凭据脱敏的行为契约（`AC-01`–`AC-09`）。

## Requirements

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

### Requirement: 授权分组、精确批量撤权与统计

控制接口登记票据时 MAY 接收 `scope` 表单字段。`scope` 长度必须为 1～128，只允许 ASCII 字母、数字、`_`、`.`、`:` 和 `-`；相同票据重复登记时流键、用途、分组和有效期状态必须一致，已登记票据不得换组。未提供 `scope` 的旧票据保持未分组语义。

`POST /control/v1/grants/revoke-group` MUST 只接受一个合法的 `scope` 参数，并按完整值精确匹配；不得支持通配符、前缀匹配或无分组票据的隐式全选。接口返回本次首次标记撤销的票据数 `revoked` 和已投递关闭请求数 `closed`，重复操作返回零。`GET /control/v1/grants/stats` MAY 接收同名 `scope` 过滤参数，返回 `active`、`revoked`、`expired`、各用途有效票据数和 `rtc_endpoints`；未分组票据只能按票据撤销。

#### Scenario: AC-13 精确分组撤权与统计

- **GIVEN** 控制面已登记多个流键、用途和分组不同的票据，其中部分 RTC 票据已绑定 UDP 端点
- **WHEN** 查询总计或指定分组统计，再对一个精确 `scope` 调用 `revoke-group`，并重复调用或使用相邻前缀、通配符和非法分组
- **THEN** 统计只包含匹配范围，首次调用只撤销该分组并关闭其连接，响应中的 `revoked` 与 `closed` 可分别核对；重复调用返回零，其他分组和未分组票据不受影响
- **AND** 非法分组、额外参数、通配符和前缀值返回 `400`，日志不包含票据原文或控制令牌

### Requirement: 鉴权源站停播后的分片引用回收

启用 RTC 鉴权的 Origin 在某流已停止、该流显式分组的发布票据已撤销、同键不存在仍有效的发布或观看票据，且不存在同键未分组发布记录时，MAY 提前释放该流的 HLS 窗口、宽限分片和复用器存储引用。单纯票据过期不得等同于显式撤权。回收前后 MUST 复核流代次，避免删除已重新发布的流；已有下载者持有的只读引用继续有效，新代次保留递增序号和不连续标记，其他有效流不受影响。

#### Scenario: AC-14 分组停播缓存回收

- **GIVEN** 鉴权 Origin 上一个显式分组流已封片并停止，发布和观看票据均已精确撤销，另有无关有效流和在途分片下载
- **WHEN** 触发停播清理，再用新观看票据请求旧流并在同键重新发布新代次
- **THEN** 旧流不再提供旧窗口，新权限不能命中旧分片，在途只读引用不被破坏；无关流保持可用，新代次使用递增序号并输出不连续标记
