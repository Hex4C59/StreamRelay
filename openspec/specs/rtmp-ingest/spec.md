# rtmp-ingest Specification

## Purpose

定义 StreamRelay 如何手写处理 RTMP 简单握手、Chunk 分块、AMF0 命令、规范化流键和单发布者互斥，使标准推流端（如 OBS）能够稳定推送原始音视频消息，并在恶意输入、冲突发布与并发断流时隔离故障。

## Requirements

### Requirement: 手写 RTMP 简单握手并校验协议版本

StreamRelay SHALL 按 RTMP 1.0 简单握手流程处理新连接：接收 1 字节 C0（必须为 `0x03`）与 1536 字节 C1，发送 S0（`0x03`）、1536 字节 S1 及回显 C1 内容的 1536 字节 S2，随后校验并消费 1536 字节 C2 后进入消息阶段。握手解析必须容忍任意分段与合并到达，并受空闲超时与写超时约束。

#### Scenario: AC-01 分段与合并到达的简单握手成功
- **GIVEN** 服务以 `--rtmp` 就绪并接受客户端连接
- **WHEN** 客户端在一次测试中逐字节发送 C0/C1/C2，在另一次测试中一次合并发送 C0+C1 并在收到 S0+S1+S2 后发送 C2
- **THEN** 服务端均返回 3073 字节的 S0+S1+S2，其中 S0 为 `0x03`、S2 与客户端 C1 完全一致
- **AND** 收到完整 C2 后连接转入 RTMP 消息解析阶段，紧跟在 C2 后的首条 Chunk 字节不丢失

#### Scenario: AC-02 非法版本或截断握手只断开故障连接
- **GIVEN** 一条健康连接已完成握手，另一条连接发起握手
- **WHEN** 故障连接发送非 `0x03` 的 C0 版本，或在握手未完成时断开/触发空闲超时
- **THEN** 服务端立即关闭故障连接并记录拒绝原因，不进入消息阶段
- **AND** 进程不崩溃，健康连接与后续新连接不受影响

### Requirement: 正确解析和封装 RTMP Chunk 流与扩展时间戳

服务 SHALL 显式按大端序读写 RTMP Chunk Basic Header（1/2/3 字节 `csid`）、Message Header（fmt 0/1/2/3）及扩展时间戳（当 24 位时间戳为 `0xFFFFFF` 时紧跟 4 字节无符号整数）。服务必须支持多 `csid` 交错分块、动态 `Set Chunk Size`（type 1）与 `Abort`（type 2）消息，并对入站 Chunk Size、单条消息长度和活跃 `csid` 状态施加明确上界。

#### Scenario: AC-03 多 csid 交错、压缩头与动态 Chunk Size 重组
- **GIVEN** 独立构造的 RTMP 字节样本包含 1/2/3 字节 `csid`、fmt 0/1/2/3 头部、交错发送的多条长消息，以及将入站 Chunk Size 从默认 128 字节改为 4096 字节的 `Set Chunk Size` 控制消息
- **WHEN** 样本按逐字节分段和按随机分块两种方式送入解析器
- **THEN** 重组出的每条消息的 `message_type_id`、`stream_id`、`timestamp` 和负载字节均与样本预期完全一致
- **AND** `Set Chunk Size` 生效后紧随其后的分块按新块大小解析，不串包、不丢字节

#### Scenario: AC-04 扩展时间戳读写与续块延续
- **GIVEN** 构造时间戳大于等于 `0xFFFFFF`（含 `0xFFFFFF`、`0x1000000` 与接近 32 位上限）且跨越多个 Chunk 的消息样本，覆盖 fmt 0、1、2、3
- **WHEN** 样本分别经解析器解码与编码器封装
- **THEN** 解析器在 fmt 0/1/2 以及对应的 fmt 3 续块中均正确读取 4 字节扩展时间戳，编码器输出与独立样本字节一致
- **AND** 不触发整数溢出或误将负载前 4 字节当作扩展时间戳

#### Scenario: AC-05 异常 Chunk 长度、超限消息与 Abort 处理
- **GIVEN** 分别构造 Chunk Size 为 `0` 或大于 `65536` 的控制消息、单条控制消息超过 `64 KiB`、单条媒体消息超过 `2 MiB`、以及中途收到 `Abort`（type 2）丢弃未完成分块的样本
- **WHEN** 解析器处理上述输入
- **THEN** 收到 `Abort` 时仅丢弃对应 `csid` 尚未重组完成的半包，同连接其他 `csid` 正常继续
- **AND** 遇到非法 Chunk Size、超限消息或截断后对端断开时明确返回协议错误并关闭该连接，无越界读写或内存泄漏

### Requirement: 手写 AMF0 最小子集并防范畸形负载

服务 SHALL 手写 AMF0 编解码器，支持推流控制所需的 Number（`0x00`）、Boolean（`0x01`）、String（`0x02`）、Object（`0x03`）、Null（`0x05`）、ECMA Array（`0x08`）与 Object End（`0x09`），解析前必须校验剩余字节长度与最大嵌套深度（16 层）。

#### Scenario: AC-06 独立字节样本的 AMF0 读写与畸形拒绝
- **GIVEN** 独立构造的 AMF0 字节样本，包含正常 `connect`/`publish` 参数对象与嵌套 ECMA Array，以及非法类型标记、截断字符串、缺少结束符和嵌套深度超过 16 层的畸形样本
- **WHEN** 对正常样本执行解码与重新编码，对畸形样本执行解码
- **THEN** 正常样本的字段名、数值、布尔、字符串与空值全部准确还原，编码字节符合 AMF0 规范
- **AND** 所有畸形样本均返回明确解析错误，不发生越界读取、递归爆栈或崩溃

### Requirement: 按状态机处理推流信令并接收音视频消息

服务 SHALL 按 `connect` → `createStream` → `publish` 顺序驱动推流会话：收到 `connect` 后下发 `Window Acknowledgement Size`、`Set Peer Bandwidth`、`Set Chunk Size`（4096 字节）及 `_result`；兼容 OBS 常见的 `releaseStream` 与 `FCPublish`；收到 `createStream` 返回 `_result` 与有效 `stream_id`；收到 `publish` 并成功占位后返回 `onStatus(NetStream.Publish.Start)`。发布建立后持续接收元数据（type 18）、音频（type 8）和视频（type 9）消息，并响应 `User Control` 的 `PingRequest` 与按窗口发送 `Acknowledgement`。

#### Scenario: AC-07 完整推流信令序列与控制应答
- **GIVEN** 已完成握手的客户端按顺序发送 `connect`（含 `app` 与 `tcUrl`）、`releaseStream`、`FCPublish`、`createStream` 和 `publish`
- **WHEN** 服务端逐条处理命令，并在期间收到一条 `PingRequest`
- **THEN** 服务端依次返回协议控制消息、`connect` 的 `_result`、`createStream` 的 `_result`（`stream_id = 1`）以及 `onStatus`（`code = "NetStream.Publish.Start"`）
- **AND** 对 `PingRequest` 回送带原时间戳的 `PingResponse`，连接进入活跃发布状态

#### Scenario: AC-08 越序命令与不支持的拉流命令被拒绝
- **GIVEN** 已完成握手的连接处于未 `connect` 或未 `createStream` 状态，或已 `createStream` 但发送 `play` 命令
- **WHEN** 客户端发送越序的 `createStream`/`publish`、携带不匹配 `stream_id` 的 `publish`，或发送 `play` 命令
- **THEN** 服务端不注册任何发布者，返回错误响应或关闭该连接并记录原因
- **AND** 同一服务上其他活跃推流不受影响

#### Scenario: AC-09 持续接收元数据与原始音视频消息
- **GIVEN** 客户端已收到 `NetStream.Publish.Start`
- **WHEN** 客户端持续发送 `@setDataFrame`/`onMetaData`（type 18）、Audio（type 8）与 Video（type 9）消息，包含跨 Chunk 的大帧和扩展时间戳
- **THEN** 发布会话按原顺序完整收到每条消息的类型、时间戳和原始负载字节，不因持续推流触发空闲超时
- **AND** 当输入累计超过窗口大小时按协议发送 `Acknowledgement`（type 3），不阻塞工作线程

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

### Requirement: 推流并发安全、停机清理与 OBS 真实互操作

服务 SHALL 在多工作线程并发抢占流键、并发断流和 2 秒限时停机时保持内存与线程安全，并能与标准 OBS Studio 客户端独立完成推流互操作验证（不依赖 LiveMesh）。

#### Scenario: AC-13 推流期间停机与并发抢占回归
- **GIVEN** 多路客户端在多线程模式下并发抢占同一流键、推流与断开，并在活跃推流期间向进程发送 `SIGINT` 或 `SIGTERM`
- **WHEN** 分别在 `debug`、`release`、`asan-ubsan` 与 `tsan` 预设下执行自动化测试
- **THEN** 进程在 2 秒期限内正常退出（退出码 0）并释放端口，所有发布占位与连接资源归零
- **AND** ASan/UBSan 与 TSan 均无内存错误、泄漏或数据竞争

#### Scenario: AC-14 OBS Studio 独立推流互操作
- **GIVEN** 在 Linux 下启动 `streamrelay --rtmp --port 1935`，不启动 LiveMesh
- **WHEN** 使用 OBS Studio 向 `rtmp://127.0.0.1:1935/live`（流密钥如 `demo`）持续推送 H.264/AAC 流，期间另起一路同键推流，随后停止 OBS 再重新推流
- **THEN** OBS 成功建立推流并稳定持续，服务端日志记录发布开始、持续收到的音视频消息统计及流键（不含原始负载或查询凭据）
- **AND** 第二路同键推流被拒绝且不影响 OBS，OBS 停止后可立即重新推流成功
