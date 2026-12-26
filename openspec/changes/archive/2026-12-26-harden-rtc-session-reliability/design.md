# Design: RTC 会话与撤权可靠性加固（StreamRelay）

## Context

现状与问题见 `proposal.md`。`RtcServer` 由单个 RTC 线程独占修改 `endpoints_`、`streams_`、`state_snapshots_`，用 `state_mutex_` 保护对控制查询线程的可见性；`GrantStore` 用自身互斥锁串行化 `authorize`、`revoke`、`detach` 与 `sweep_expired`，并在撤销/过期时于持锁状态下同步调用登记时保存的 `post_task`。本设计不改变线程归属，只调整状态结构与调用顺序。

## Goals / Non-Goals

- Goals：端点按地址直接索引；重复接入幂等且不重复扇出；发布冲突有确定语义；端点空闲超时与票据失效分离；撤销返回后不再转发；流状态与历史代次有界；保持 `HELLO`/`KEEPALIVE` 与 RTP 扇出兼容。
- Non-Goals：媒体处理、RTCP、ICE/DTLS/SRTP、多实例、票据持久化与容量压测；见 `proposal.md` 非目标。

## Decisions

### 1. 端点表按地址索引，移除按 id 校验

- `endpoints_` 改为 `unordered_map<EndpointKey, shared_ptr<Endpoint>, EndpointKeyHash>`；`handle_datagram` 与 `handle_hello` 直接按 `(address, port)` 查找，不再线性扫描。
- `post_task` 闭包捕获 `(id, EndpointKey)`，调用 `remove_endpoint(id, key)`：只有表中该地址的端点 `id` 匹配时才移除。这样旧端点的迟到移除不会误删同地址复用的新端点。
- 备选：保留 `id → endpoint` 主表再加 `key → id` 索引；两表一致性维护更繁琐，且 `post_task` 仍需 id 校验，故选单表按地址索引。

### 2. 重复 HELLO 幂等

`handle_hello` 在 `state_mutex_` 内按地址查找已有端点：

- 已存在且 `(stream_key, token, purpose)` 完全相同：刷新 `last_seen`，回复 `HELLO_OK\n`，不调用 `authorize`、不新增端点、不改代次、不重复加入 `listeners`。已有 `KEEPALIVE` 与扇出保持单份。
- 已存在但参数不同：回复 `HELLO_DENIED\n`（保持现行 AC-RTC-02 语义）。客户端切换流或票据需使用新的本地 UDP 端口或等待空闲/撤销后重连。

`max_endpoints` 只在新建端点时检查，重复 `HELLO` 不占容量。

### 3. 同流键发布冲突：最新有效票据接管

- 另一地址以有效 `rtc_publish` 票据通过鉴权并激活时，若该 `stream_key` 已有发布端：移除旧发布端端点（同地址索引与 `endpoints_`），对旧票据连接调用 `detach(oldToken, oldId)`（不撤销旧票据）；`stream.publisher` 指向新端点，`generation = next_generation_++`，`rtp_packets`/`dropped` 归零；`listeners` 保留，继续接收新代次。
- 旧发布端之后的数据报不再属于已登记地址，RTP 被丢弃；其旧票据仍有效，重新 `HELLO` 可再次接管。
- 备选：拒绝新发布端直到旧端撤销或超时。接管与 RTMP 重新发布换代（新代次结束旧代次）的现有语义一致，也避免客户端换端口重连时等待 30 秒空闲超时；只有有效 `rtc_publish` 票据持有者能接管，风险与票据分发相同。

### 4. 保活、空闲超时与票据失效分离

- 报文约定：已登记端点发送 `PING\n`（兼容 `PING\r\n`）刷新 `last_seen` 并收到 `PONG\n`；未知地址的 `PING` 静默丢弃。来自已登记端点的任意数据报（含发布端 RTP、重复 `HELLO`）同样刷新 `last_seen`。服务端按 `keepalive_interval` 向所有活动端点发送 `KEEPALIVE\n`。
- 空闲超时（`idle_timeout`）：在 `state_mutex_` 内收集并移除端点、从流与快照摘除、清理空流；解锁后尽力向该地址发送一次 `TIMEOUT\n`，并调用 `grants_->detach(token, id)`。**不调用 `revoke`**，票据在自身有效期或显式撤销前仍有效，原票据可重新 `HELLO` 得到 `HELLO_OK\n`。
- 票据过期或被撤销：仍由 `GrantStore` 经 `post_task` 同步移除端点，不发送状态报文；旧票据再次 `HELLO` 得到 `HELLO_DENIED\n`（`sweep_expired` 清掉票据记录，`revoke` 置 `revoked`）。
- `TIMEOUT\n` 是尽力发送，只帮助仍在监听的客户端区分「端点超时、票据可复用」与「票据失效」；客户端也可以从 `PONG`/`KEEPALIVE` 停止推断并重新 `HELLO`。

### 5. 登记与撤权并发：先预占再授权

- 新端点流程：`state_mutex_` 内完成冲突检查、容量检查并插入 `authorized=false` 的预占端点（同时写入地址索引，`last_seen=now`）→ 解锁 → 调用 `grants_->authorize(token, stream_key, purpose, ctx)`，`ctx.connection_id = id`，`post_task` 捕获 `(id, key)` → 若授权失败，重新加锁按 id 移除预占并回复 `HELLO_DENIED\n` → 若成功，重新加锁：若该 id 已不在表中（授权期间被撤销/过期回调同步移除），解锁后 `detach` 并回复 `HELLO_DENIED\n`；否则置 `authorized=true`、挂入流表（含发布接管）、更新快照，解锁后回复 `HELLO_OK\n`。
- 撤销路径保持同步：`GrantStore::revoke` 持锁调用 `post_task` → `remove_endpoint(id, key)` 获取 `state_mutex_` 并移除端点，因此撤销返回时端点已不在表中，`handle_rtp` 的扇出循环也在 `state_mutex_` 内完成，返回后不再有该端点的在途转发。
- 锁顺序固定为 `GrantStore::mutex_` → `state_mutex_`（仅 `post_task` 路径）；RTC 线程只在**不持有** `state_mutex_` 时调用 `GrantStore`（`authorize`、`detach`、`sweep_expired`）。预占方案使 `authorize` 在锁外执行，避免与同步 `post_task` 形成环。预占端点不会进入快照或 `KEEPALIVE`（同一线程在 `handle_hello` 内完成，控制查询只读快照）。
- 为确定性复现「授权返回后、激活前撤销」的交错，`RtcConfig` 增加空默认的测试钩子 `after_authorize`（在 RTC 线程、`authorize` 返回后调用，生产留空）；单元测试用它同步触发撤销并断言得到 `HELLO_DENIED` 且无残留端点。

### 6. 流清理、代次与有界性

- 端点移除（撤销、过期、空闲、接管）后统一检查所属流：无发布端且无订阅端时删除 `streams_` 与 `state_snapshots_` 条目，`state(key)` 对未知键返回全零；否则更新快照。
- `next_generation_` 全局单调递增，仅在新发布端激活（首次或接管）时递增，不复用。
- `endpoints_` 以 `max_endpoints` 为上限；`streams_`/`state_snapshots_` 只含活动流；`GrantStore::connections` 通过撤销清理或空闲 `detach` 保持有界。新增 `RtcServer::endpoint_count()` 与 `stream_count()` 只读诊断方法（加锁读取），供单元测试断言清理与有界性，不暴露到控制接口。

### 7. 配置选项

- `src/main.cpp` 增加 `--rtc-idle-timeout-ms`（`parse_int_in_range(text, 1, 3600000)`，默认 30000），未提供 `--rtc-port` 时抛出配置错误并以 `START_FAILED` 非零退出；传入 `RtcConfig::idle_timeout`。`keepalive_interval` 保持默认 1000ms（单元测试可直接设置 `RtcConfig`）。

## Risks / Trade-offs

- 新增 `PING`/`PONG`/`TIMEOUT` 是公开 UDP 报文扩展 → 只增不改；旧测试对端不发 `PING` 时仍按任意数据报刷新活跃，空闲默认 30 秒，`tools/rtc_peer.py` 同步更新。LiveMesh 适配器不直接使用 RTC 数据面，无下游破坏。
- 发布接管使旧发布端立即停止 → 符合换端口重连与 RTMP 换代语义；两个同时存活的发布端会以最新 `HELLO` 为准，需由票据唯一持有约束。
- 同步 `post_task` 在 `GrantStore` 锁内等待 `state_mutex_`（可能等待单次扇出循环） → 扇出为非阻塞 `sendto` 且有 `max_endpoints` 上限，等待有界；保持撤销返回即停的强语义。
- 流清空后查询旧流键返回全零、不保留上次代次 → 依赖方以代次递增判断新旧，不依赖已结束流的快照；现有测试与 LiveMesh 均未依赖旧快照。
- 预占端点若在 `authorize` 期间被撤销会回复 `HELLO_DENIED\n` → 与「已撤销票据拒绝」一致；客户端按拒绝处理。

## Open Questions

- 无阻塞实现的未决问题；`proposal.md` 的三项待确认事项（发布接管策略、`PING`/`PONG`/`TIMEOUT` 报文、`--rtc-idle-timeout-ms`）确认后即可按本设计实施。
