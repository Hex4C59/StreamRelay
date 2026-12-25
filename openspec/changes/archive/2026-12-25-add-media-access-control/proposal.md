# Proposal: 媒体访问控制与主动撤权（StreamRelay）

## 背景与目标

StreamRelay 当前只按规范化流键接受 RTMP 发布与 HTTP-FLV/HLS 播放，不校验任何媒体凭据，也没有按连接撤销或查询流状态的控制接口。LiveMesh 的 StreamRelay 适配器因此只能派生不带令牌的地址，在发放地址时直接伪造就绪，对撤权请求一律返回 `RevokeDenied`。

本变更给 StreamRelay 增加可选的媒体访问控制：受信控制面预先登记短期媒体票据；StreamRelay 在发布、FLV 播放和 HLS 入口校验票据，支持按票据主动断流，并向控制面提供流就绪与订阅状态查询。它为 LiveMesh 的真实授权、真实就绪确认和主动撤权提供上游能力。

## 现状（已核对）

- `normalize_stream_key` 与 `normalize_http_stream_key` 会剥离查询参数，`?token=` 不参与流键计算，可作为携带票据的位置。
- RTMP `RtmpSession::handle_publish` 只检查重复发布；`HttpFlvSession` 的 FLV、HLS 播放列表和分片入口没有鉴权。
- 网络层已能向指定连接投递任务并 `close_now(reason)`（`SessionContext::post_task`、`ConnectionWriter`）。
- `StreamHub` 已有 `is_stream_ready`、`subscriber_count`、`is_stream_active`；`PublishRegistry` 只有活动计数，没有按流查询发布代次的方法。
- 构建只链接 Threads 和 GoogleTest，当前环境没有可用的 OpenSSL 开发头文件，不引入新的第三方依赖。

## 范围

- 新增可选的鉴权模式：启动参数 `--control-port <port>` 与 `--control-token <value>`（或环境变量 `STREAMRELAY_CONTROL_TOKEN`）同时给出才开启；只给其一时以配置错误非零退出。未开启时行为与现状一致。
- 控制接口只监听回环地址，调用方必须携带 `X-Control-Token`：
  - `POST /control/v1/grants`：登记票据（token、stream_key、purpose、expires_at_ms）。
  - `POST /control/v1/grants/revoke`：撤销票据并关闭使用该票据的活动连接。
  - `GET /control/v1/streams?stream_key=...`：查询发布代次、就绪状态与订阅者数。
- 票据校验：RTMP 发布、HTTP-FLV 播放、HLS 播放列表与分片统一校验票据的用途、流键、有效期与撤销状态。
- 主动断流：撤销观看票据关闭该票据的 HTTP-FLV 连接并拒绝后续 FLV/HLS 请求；撤销发布票据关闭发布连接、释放流键并结束该流；到期票据同样拒绝并关闭活动连接。
- 自动化测试、文档与 AGENTS 索引同步。

## 非目标

- 不持久化票据；StreamRelay 重启后票据失效，由 LiveMesh 重新签发（恢复策略另行确认）。
- 不主动回调 LiveMesh 通知发布者意外掉线或流结束；就绪由 LiveMesh 轮询状态获得，意外掉线的业务处理另行立项。
- 不做 RTC、混流、转码、账号体系或管理后台。
- 不改变无鉴权模式的既有协议与容量结论。

## 受影响能力

- `rtmp-ingest`、`http-flv-playback`、`hls-playback`、`server-lifecycle` 的增量行为；新增 `media-access-control` 能力。
- 下游 LiveMesh 适配器与 Windows 客户端，见 LiveMesh 变更 `add-real-media-authorization`。

## 验收编号

- `AC-01` 开启鉴权后，缺失、伪造、错用途、错流键或过期票据的发布与播放请求被拒，不产生流、不计订阅者
- `AC-02` 有效发布票据完成真实推流，状态查询在收到配置与 IDR 前 `ready=0`、之后 `ready=1`
- `AC-03` 有效观看票据可中途加入 FLV/HLS 并收到媒体；票据与用途、流键绑定
- `AC-04` 撤销观看票据后其活动连接被关闭且不再收到媒体，其他观众不受影响，重复撤销幂等
- `AC-05` 撤销发布票据后发布连接关闭、流键释放、订阅者收到流结束，旧票据不能重新发布
- `AC-06` 票据到期后新请求被拒且活动连接被关闭
- `AC-07` 控制接口鉴权、幂等与畸形或超限输入的安全拒绝
- `AC-08` 未启用鉴权时独立 OBS/VLC 与既有进程行为不变
- `AC-09` 全量 CTest 回归通过，日志与错误输出不包含票据值
