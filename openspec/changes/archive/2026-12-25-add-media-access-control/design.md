# Design: 媒体访问控制与主动撤权（StreamRelay）

## 1. 总体方案

采用「控制面登记不透明票据 + 服务端本地校验」的方案，不实现签名令牌：

```text
LiveMesh 适配器 ──(HTTP + X-Control-Token)──► 控制接口线程 ──► GrantStore（互斥）
                                                    │                 │
                                                    │                 ├─ 登记 / 撤销 / 过期
                                                    │                 └─ 活动连接登记（post_task 关闭闭包）
                                                    ▼
RTMP / FLV / HLS 会话 ──(入口校验 token)──► GrantStore
```

- 票据是 32 字节随机值的 base64url 文本，由 LiveMesh 生成。StreamRelay 只按票据文本做定长哈希后索引，不打印原文。
- 选择不透明票据登记而非 HMAC 签名令牌：无需新增密码库依赖；撤销是即时的本地状态；签发方与校验方只共享控制接口令牌。代价是 StreamRelay 必须能访问控制接口且票据不跨重启保留。

## 2. 票据模型

- `Grant{stream_key, purpose(publish|watch), expires_at_ms, revoked}`，键为票据文本的 FNV-1a 64-bit 哈希（控制接口仅回环、票据不持久化，无需密码学哈希）。
- 用途绑定：`publish` 票据只能用于发布，`watch` 票据只能用于播放；两者都绑定规范化流键，不匹配即拒绝。
- 同一票据可被多个观看连接使用（重连时旧连接可能尚未关闭），撤销时一并关闭。发布票据只允许一个活动发布者，沿用 `PublishRegistry` 的互斥。
- 有效期由 `expires_at_ms` 给出，Unix epoch 毫秒，由 LiveMesh 与 StreamRelay 共用系统时钟；过期条目由定时扫描清理并关闭其活动连接。
- 撤销是幂等操作，未知或已撤销的票据也返回成功，便于控制面重试。

## 3. 控制接口

监听独立回环端口（`--control-port`），使用阻塞式小线程实现，仅处理三个端点；限制请求行、头部与正文大小（头部 8 KiB、正文 4 KiB），设置读写超时，请求串行处理。参数使用 `application/x-www-form-urlencoded`，响应为手写 JSON。

| 方法 | 路径 | 参数 | 响应 |
| --- | --- | --- | --- |
| POST | `/control/v1/grants` | `token`、`stream_key`、`purpose`、`expires_at_ms` | `{"ok":true}`；重复登记同 token 幂等 |
| POST | `/control/v1/grants/revoke` | `token` | `{"ok":true,"closed":N}`；未知票据 `closed=0` |
| GET | `/control/v1/streams?stream_key=...` | `stream_key` | `{"publishing":bool,"generation":N,"ready":bool,"subscribers":N}` |

- 所有请求必须带 `X-Control-Token`，缺失或不等返回 `403`；令牌比较使用固定时间比较。
- `ready` 取 `StreamHub::is_stream_ready`（已收到视频配置与 IDR）；`publishing` 与 `generation` 来自 `PublishRegistry` 新增的按流查询；`subscribers` 取 `StreamHub::subscriber_count`。
- 控制线程只访问互斥保护的 `GrantStore`、`StreamHub`、`PublishRegistry`，并通过登记时保存的 `post_task` 闭包把关闭操作投递到连接所属 Worker，不直接触碰其他线程的连接表。

## 4. 校验入口

- 提取查询参数中的 `token`（复用现有查询剥离逻辑，不改变流键规范化结果）。
- RTMP `handle_publish`：规范化流键后、`registry.try_acquire` 前校验 `purpose=publish` 且流键一致；失败发送 `NetStream.Publish.Unauthorized` 错误状态并关闭连接，不创建流。重复发布仍返回原有 `BadName`。
- HTTP-FLV：解析请求后、`acquire_flv`/订阅前校验 `purpose=watch` 且流键一致；失败返回 `403 Forbidden` 并关闭，不订阅、不计入订阅者。
- HLS：播放列表与分片请求使用同一校验；播放列表生成时把票据带入分片 URL（查询参数）。失败返回 `403`。
- 校验通过后把连接登记到 `GrantStore`：记录连接 ID、所属 Worker 的 `post_task` 闭包和会话存活标志。会话 `on_close` 或析构时注销。

## 5. 主动关闭与生命周期

- 撤销/过期时，`GrantStore` 取出该票据的活动连接，逐个调用其 `post_task`，在连接所属 Worker 线程执行 `close_now("revoked")` 或 `close_now("expired")`。
- 观看连接：`close_now` 使会话不再推送媒体并关闭 socket；`on_close` 注销订阅与连接登记。
- 发布连接：关闭后触发既有 `release_publish`，`StreamHub::on_publish_stop` 让订阅者收到流结束（Chunked 终止块），流键释放后可被新票据重新发布（新代次）。
- 撤销接口在把关闭任务投递到各 Worker 后返回 `closed` 计数；测试以 TCP 关闭与不再收到媒体为确认口径。
- 并发：`GrantStore` 互斥；`post_task` 失败（连接已关闭或任务队列满）按已关闭处理；旧连接关闭不得影响使用新票据建立的新连接。
- 过期扫描挂在既有 `on_tick` 定时回调上，只做状态摘取与投递，不在回调中阻塞网络读写。

## 6. 失败与边界

- 控制接口错误只影响对应请求，不影响已有连接与进程；畸形或超限输入返回 `400`。
- 未配置控制端口/令牌时 `auth_enabled=false`，所有入口跳过校验，`--control-port` 无令牌或反向组合启动失败；控制端口绑定失败时进程以非零状态退出，避免回退到无鉴权模式。
- 票据不持久化；重启后旧票据全部失效，LiveMesh 需要重新登记。该恢复语义不在本变更范围。
- 日志、错误状态描述和访问记录不得包含 `token` 原文；只记录流键、用途、结果与关闭原因。

## 7. 替代方案与代价

- **HMAC 签名票据**：无需登记即可离线校验，但本机没有 OpenSSL 开发库，需要自实现 SHA-256/HMAC，且撤销仍需本地黑名单与连接表。放弃。
- **每次请求回调 LiveMesh 校验**：实现最小，但每次发布/播放都依赖控制面在线与低延迟，且撤销仍需连接表。放弃。
- **只校验发布、播放保持开放**：无法满足撤权目标。放弃。

## 8. 验证方法

- 单元测试：票据校验矩阵、过期、撤销幂等、控制接口鉴权与畸形输入、并发登记/撤销、日志脱敏。
- 进程/集成测试：开启鉴权后通过真实 socket 完成 RTMP 发布、FLV/HLS 播放、状态查询、撤销断流与重新发布；未开启鉴权时回归既有 OBS/VLC 场景。
- Linux 构建、CTest 全量回归；涉及并发生命周期时另跑 ASan/UBSan 与 TSan 预设。
