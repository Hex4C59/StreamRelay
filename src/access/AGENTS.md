# AGENTS.md (`src/access/`)

实现可选媒体鉴权的不透明票据存储、连接登记、主动断流与回环控制接口。

## 目录与文件说明

| 名称 | 类型 | 作用说明 |
| :--- | :--- | :--- |
| `control.hpp` | 文件 | `Purpose`、`StreamState`、`GrantStore`、`ControlServer` 与控制配置声明 |
| `control.cpp` | 文件 | 票据登记/校验/单票与精确分组撤销/到期扫描和分用途脱敏计数、精确流键的停播缓存回收资格检查、连接关闭任务投递、回环 HTTP 控制端点与流状态查询 |

## 模块约束

- 控制接口仅绑定 `127.0.0.1`，所有请求以固定时间比较 `X-Control-Token`；头部上限 8 KiB、正文上限 4 KiB，读写超时 2 秒。
- 票据用途（`Purpose`）分为 `kPublish`（RTMP 推流）、`kWatch`（HTTP-FLV/HLS 观众播放）与 `kRelay`（HTTP-FLV 回源，Edge 在 `X-Relay-Token` 头携带）；另有 RTC 发布和订阅（`kRtcPublish` / `kRtcListen`），五种用途严格隔离，不可跨用途通过 `verify`/`authorize`。`kRelay` 不在本目录被直接解析，由 `protocol/flv/http_session.cpp` 在开启鉴权的 Origin 上校验（HLS 不豁免回源票据）。
- 票据以 FNV-1a 64-bit 哈希索引，有效期使用 Unix epoch 毫秒；票据不持久化，日志不输出票据原文或控制令牌。
- `GrantStore::authorize` 在同一把锁下校验票据并登记连接，不能把校验与登记拆开。撤销条目保留到原到期时间，防止重复登记恢复旧票据。
- 跨线程关闭连接必须通过会话登记时保存的 `post_task` 投递到所属 Worker，不直接触碰其他线程的连接表。普通任务队列满时由 Worker 的独立关闭路径兜底。
