# http-flv-playback Specification

## Purpose

定义 StreamRelay 如何手写解析 HTTP/1.1 FLV 拉流请求、封装标准 FLV Header/Tag/PreviousTagSize 与 HTTP Chunked 响应，并通过非阻塞冷流等待、跨线程代次安全投递和队列硬上限/写超时实现慢观众隔离，使播放器能够中途加入并持续稳定观看直播。

## Requirements

### Requirement: 手写 FLV Header、Tag 与 PreviousTagSize 封装并支持扩展时间戳

FLV 封装器 SHALL 按大端序显式生成 9 字节 FLV Header（`FLV`、`0x01`、标志位 `0x05`、DataOffset `9`）及 4 字节 `PreviousTagSize0`（`0`），并将只读 `MediaPacket` 封装为 11 字节 Tag Header（TagType `18`/`9`/`8`、24 位 DataSize、24 位低位时间戳 + 8 位高扩展时间戳、24 位 StreamID `0`）、原始负载与 4 字节 `PreviousTagSize = 11 + DataSize`。

#### Scenario: AC-01 独立字节样本校验 FLV Header 与各类 Tag
- **GIVEN** 独立构造的 `Script`（metadata）、`Video`（H.264 seq header / NALU）和 `Audio`（AAC seq header / raw frame）`MediaPacket`
- **WHEN** 封装器分别编码 FLV Header 与各 Tag（含 32 位时间戳大于 `0xFFFFFF` 的边界值，如 `0x01020304`）
- **THEN** FLV Header 字节精确等于 `46 4C 56 01 05 00 00 00 09 00 00 00 00`
- **AND** 每个 Tag 的 TagType、大端 24 位 DataSize、拆分后的 24+8 位时间戳、StreamID `0`、负载内容与末尾 `PreviousTagSize` 均与 FLV 规范字节逐字节一致

#### Scenario: AC-02 HTTP/1.1 Chunked 封装与短写续传边界
- **GIVEN** 一组已封装的 FLV Header 和 Tag 字节块
- **WHEN** 经 HTTP Chunked 编码输出并在模拟短写（每次仅接受少量字节及 `EAGAIN`）的发送路径上发送
- **THEN** 每个 FLV 单元以 `<hex-size>\r\n<bytes>\r\n` 完整编码，响应头包含 `HTTP/1.1 200 OK`、`Content-Type: video/x-flv`、`Transfer-Encoding: chunked`、`Cache-Control: no-cache`、`Access-Control-Allow-Origin: *`
- **AND** 短写后严格从原偏移继续发送剩余字节，不跳过、不重复、不截断已开始发送的 Chunk，流结束时发送 `0\r\n\r\n`

### Requirement: 手写 HTTP/1.1 请求解析并复用规范化流键

HTTP-FLV 会话 SHALL 手写解析 `GET` 与 `OPTIONS` 请求（容忍逐字节分段与粘包），限制请求头最大 `8 KiB`，并将 `Host` 与请求路径 `/<app>/<stream>.flv?query` 规范化为与 RTMP 推流一致的流键。

#### Scenario: AC-03 分段到达、流键等价映射与 OPTIONS 预检
- **GIVEN** RTMP 已在 `__defaultVhost__/live/demo` 建立活跃推流
- **WHEN** HTTP 客户端分别以逐字节分段方式发送 `GET /live/demo.flv?token=abc HTTP/1.1`、`GET /live/demo HTTP/1.1` 与 `OPTIONS /live/demo.flv HTTP/1.1`
- **THEN** 前两者均命中同一规范化流键并进入 FLV 播放响应；`OPTIONS` 返回 `204 No Content` 与 CORS 允许头并保持或干净结束连接

#### Scenario: AC-04 非法 HTTP 请求、超长请求头与未知流错误响应
- **GIVEN** 服务端运行中
- **WHEN** 客户端分别发送 `POST /live/demo.flv`、畸形请求行、包含 `..` 路径穿越的 URL、超过 `8 KiB` 的请求头，或请求不存在的流 `GET /live/missing.flv`
- **THEN** 非法方法、畸形请求、路径穿越和超长头返回 `400 Bad Request`（或 `405`）并关闭该连接，进程与其他连接不受影响
- **AND** 不存在活跃发布者的流立即返回 `404 Not Found` 并关闭连接

### Requirement: 热流中途加入与非阻塞冷流限时等待

HTTP-FLV 会话 SHALL 在不阻塞 Reactor 工作线程的前提下接入 `StreamHub`：热流立即按序输出 HTTP 响应头、FLV Header、元数据、音视频配置与当前 GOP 快照（至末包 `N`），再无缝衔接实时包 `N+1`；已发布但尚无可解码起点的冷流进入非阻塞等待，就绪即发，超时返回 `504 Gateway Timeout`。

#### Scenario: AC-05 热流中途加入与 RTMP 到 HTTP-FLV 端到端衔接
- **GIVEN** RTMP 发布者已推送元数据、H.264 配置、AAC 配置、真实 IDR 与若干后续帧并持续推流
- **WHEN** HTTP-FLV 客户端中途请求 `/live/demo.flv`
- **THEN** 客户端收到合法 `200 OK` + Chunked + FLV Header + Script/Video Config/Audio Config + 最新 IDR 起连续的帧流，与后续实时帧之间无丢包、无重复、无乱序

#### Scenario: AC-06 冷流非阻塞等待就绪与超时 504
- **GIVEN** RTMP 发布者已完成 `publish` 但尚未发送视频配置或真实 IDR
- **WHEN** HTTP 客户端请求该流，一次在等待期限内收到配置与 IDR，另一次直到超时仍未收到
- **THEN** 等待期间同一 Reactor 上的其他健康连接读写完全不受阻塞
- **AND** 就绪场景立即开始发送 `200 OK` 和 FLV 数据；超时场景返回 `504 Gateway Timeout` 并自动注销等待订阅

### Requirement: 跨线程代次安全投递与慢观众隔离

所有跨工作线程向观众连接投递的媒体数据 MUST 经由观众所属 `Worker` 的有界队列与 `ConnectionId`（槽位 + 代次）校验执行，禁止跨线程直接操作 socket。HTTP-FLV 发送路径 SHALL 共享只读媒体负载并通过分散写输出，不按观众人数复制原始媒体负载。每位观众受低水位、高水位（软阈值）、硬上限、写超时与等待恢复 IDR 时限约束：超过高水位时在不截断已部分发送块的前提下按 GOP 跳帧并等待新 IDR 恢复；仅在超硬上限、写超时或长期无 IDR 时断开该观众连接。

#### Scenario: AC-07 慢观众停读仅断开自身，发布者与正常观众不受影响
- **GIVEN** 1 路 RTMP 发布者持续推流，同时有正常观众 A 与慢观众 B 订阅同一 HTTP-FLV 流
- **WHEN** 慢观众 B 停止读取 socket，直至其发送队列达到硬上限、触发写超时或等待恢复 IDR 超时
- **THEN** 服务端仅断开慢观众 B、释放其全部在途负载引用并自动注销其在 `StreamHub` 的订阅
- **AND** RTMP 发布者持续正常收包，正常观众 A 全程连续收到完整无缺的 FLV 数据

#### Scenario: AC-08 观众断连与 fd 复用时旧代次投递安全丢弃
- **GIVEN** 观众 B 已断开并注销订阅，其底层槽位/fd 随后被新连接 C 复用
- **WHEN** 仍有来自发布者线程的旧投递任务携带着 B 的 `ConnectionId` 到达观众所属 `Worker`
- **THEN** `Worker` 校验代次不匹配后安全丢弃该旧任务并立即释放其共享负载引用，绝不向新连接 C 写入旧流数据或误关 C

### Requirement: 推流结束、重新发布与对接文档

当 RTMP 发布者断开时，正在播放的 HTTP-FLV 观众 SHALL 收到 Chunked 终止块 `0\r\n\r\n` 后干净关闭连接；重新发布后新观众可拉取到新代次画面。并发回归与四套预设测试 MUST 全量通过。

#### Scenario: AC-09 推流断开干净收尾与重推新流隔离
- **GIVEN** 观众 A 正在通过 HTTP-FLV 观看代次 `G1` 的直播流
- **WHEN** 发布者断开推流，随后新发布者以相同流键重新发布代次 `G2` 并推送新画面，观众 B 请求播放
- **THEN** 观众 A 收到 `0\r\n\r\n` 终止块并干净断开，不混入 `G2` 的任何数据
- **AND** 观众 B 仅收到 `G2` 的配置与画面，无 `G1` 残留

#### Scenario: AC-10 端到端进程测试与四套预设全量回归
- **GIVEN** WSL2 Linux 环境下启用 `--rtmp --port 0 --http-port 0`
- **WHEN** 执行 `debug`、`release`、`asan-ubsan`、`tsan` 四套 CMake 预设全量 CTest（含 `network_tests`、`rtmp_tests`、`media_tests`、`flv_tests`、`process_lifecycle`）与 `BUILD_TESTING=OFF` 的 `build/server` 独立构建
- **THEN** 所有测试 100% 通过，ASan/UBSan 无内存错误或泄漏，TSan 无数据竞争

#### Scenario: AC-11 多线程并发扇出与慢读压测
- **GIVEN** 1 路发布者持续推送含配置与多个 GOP 的音视频流，同时多路正常观众与多路随机断开/慢读观众并发接入和退订
- **WHEN** 在 `asan-ubsan` 与 `tsan` 下运行并发用例
- **THEN** 所有连接和订阅归零，无崩溃、无悬垂引用、无数据竞争

#### Scenario: AC-12 README 对接说明完备
- **GIVEN** M1.4 实现完成
- **WHEN** 审阅 `README.md`
- **THEN** 文档明确列出启动参数、RTMP 推流与 HTTP-FLV 播放地址对应样例、支持的编码，以及 `404`（找不到流）、`504`（等待超时）、重复发布与断流时对端实际看到的结果

### Requirement: FLV Script Tag 以 onMetaData 开头

FLV 封装器 SHALL 在封装元数据 `MediaPacket` 时输出符合 FLV 文件格式的脚本数据：若负载以 AMF0 字符串 `@setDataFrame`（`02 00 0D` 加 13 字节名称）开头，MUST 跳过这 16 字节，Tag 的 DataSize 与 `PreviousTagSize` 按剩余负载计算；不以该前缀开头的负载 MUST 原样输出。封装器 MUST NOT 修改共享负载。

#### Scenario: AC-01 剥离 @setDataFrame 前缀
- **GIVEN** 独立构造的元数据负载 `02 00 0D "@setDataFrame" 02 00 0A "onMetaData" 08 00 00 00 01 00 05 "width" 00 40 94 00 00 00 00 00 00 00 00 09`，时间戳 `0`
- **WHEN** 封装器编码该 Script Tag
- **THEN** 输出字节逐字节等于 Tag Header（TagType `0x12`、DataSize 为剩余负载长度）+ 从 `02 00 0A "onMetaData"` 开始的负载 + `PreviousTagSize = 11 + DataSize`
- **AND** 原 `MediaPacket` 负载字节不变

#### Scenario: AC-02 无前缀或前缀不完整的负载原样输出
- **GIVEN** 以 `02 00 0A "onMetaData"` 开头的负载、长度不足 16 字节且以 `02 00 0D "@set"` 开头的截断负载，以及名称为其他 13 字节字符串的负载
- **WHEN** 封装器分别编码
- **THEN** 三者均原样输出负载，DataSize 等于原负载长度，不越界读取

### Requirement: 冷流未就绪即结束的 HTTP 响应完整性

当 HTTP-FLV 会话处于冷流非阻塞等待（尚未向客户端发送 `HTTP/1.1 200 OK` 响应头）且订阅因流结束/代次切换触发 `on_end` 被终止时，会话 SHALL 发送完整的 `503 Service Unavailable` HTTP 响应（含状态行、`\r\n\r\n` 头结束与正文）后干净关闭，不得发送缺少 HTTP 响应头的裸 `0\r\n\r\n`。已发出 `200 OK` 并进入媒体发送阶段的连接仍按原契约在流结束时发送 `0\r\n\r\n` 终止块并关闭。

#### Scenario: AC-13 冷流等待中被流结束打断时返回合法 503 响应
- **GIVEN** 一路已 `on_publish_start` 但尚无配置/IDR 的流，HTTP-FLV 客户端 A 正在冷流等待；另有一路已发送 `200 OK` 与 FLV 头、正在持续收流的热流观众 B
- **WHEN** 流 A 在就绪前触发停流（`on_publish_stop` 或新代次替换），热流 B 所属流随后也正常断流
- **THEN** 客户端 A 收到的响应首行以 `HTTP/1.1 503 Service Unavailable` 开头，包含完整 `\r\n\r\n` 与响应体后关闭连接，不以 `0\r\n\r\n` 开头
- **AND** 客户端 B 收到 `0\r\n\r\n` Chunked 终止块后干净关闭，不出现 `503` 状态行
