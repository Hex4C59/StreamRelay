# memory-pool-and-slow-reader Specification

## Purpose

定义 StreamRelay M2.1 的有界分级内存池、只读共享负载引用与回收计量、分散写零复制多观众扇出、跨线程批量分发，以及 HTTP-FLV 慢观众的高低水位按 GOP 跳帧恢复、Tag 部分写入边界保护与配置重发行为。

## ADDED Requirements

### Requirement: 有界分级内存池与只读负载引用回收安全

媒体层 SHALL 提供有界分级内存池 `PayloadPool`，为接入校验后的音视频与元数据帧分配不可变只读负载引用；底层内存块在最后一个持有者释放前 MUST NOT 被提前复用，且内存池 MUST 统计分配次数、池命中次数、扇出负载复制次数、在途块数/字节数及回收延迟。

#### Scenario: AC-01 同一帧分发给多观众时不随人数复制媒体负载
- **GIVEN** 一路活跃流使用 `PayloadPool` 分配音视频帧负载，同时有 `N`（如 `16`）位 HTTP-FLV 观众在线订阅
- **WHEN** 发布者连续推送多帧视频与音频并经 `StreamHub` 扇出到全部观众发送队列
- **THEN** 每帧仅在接入冻结时分配并写入一次，扇出阶段 `payload_copy_count` 为 `0`，所有观众发送单元与 GOP 缓存持有同一底层只读内存地址，负载副本数不随观众人数增加

#### Scenario: AC-02 最后一个引用释放前不复用池块，断开后占用归零
- **GIVEN** 配置小容量有界 `PayloadPool`（如单档仅 2 块、总上限 `64 KiB`），并有缓存与慢观众发送队列同时持有某帧的只读引用
- **WHEN** 缓存先淘汰该帧但慢观众尚未写完，随后慢观众断开连接
- **THEN** 在慢观众持有期间，该池块不会被重新分配给后续新帧（原只读内容保持完整不变）
- **AND** 慢观众断开后，该块自动归还内存池，`in_flight_blocks` 与 `in_flight_bytes` 精确归零，回收延迟统计递增

#### Scenario: AC-03 内存池达到全局硬上限时有界拒绝并记录原因
- **GIVEN** `PayloadPool` 全局字节上限设为 `32 KiB`，且已被在途只读引用占满
- **WHEN** 继续请求分配新的媒体负载块
- **THEN** 内存池拒绝分配（不突破 `32 KiB` 硬上限，不崩溃或无限增长堆内存），递增拒绝计数并给出明确失败结果
- **AND** 释放已有引用后可立即重新分配成功

### Requirement: 分散写零复制发送队列与跨线程批量分发

网络层与 HTTP-FLV 发送路径 SHALL 使用分段只读发送单元（`SendUnit`）并通过分散写（`sendmsg`）向内核写出协议头、共享媒体负载与尾部，短写时严格按字节偏移续写；跨线程向同一 `Worker` 扇出时支持批量投递并保持 `ConnectionId`（槽位 + 代次）校验。

#### Scenario: AC-04 分散写短写续传与 Script Tag 零复制偏移
- **GIVEN** 一组包含 Script Tag（带 `@setDataFrame` 前缀）、Video Tag 与 Audio Tag 的 `SendUnit`
- **WHEN** 在每次仅写出 1–17 字节并交替返回 `EAGAIN` 的模拟/真实非阻塞 socket 上反复刷新发送队列
- **THEN** 对端收到的完整字节流与标准 HTTP Chunked + FLV 编码逐字节一致（Script Tag 跳过 16 字节前缀且不复制原负载）
- **AND** 每个单元写完后立即释放其 `PayloadRef` 引用

#### Scenario: AC-05 跨线程批量分发与代次隔离
- **GIVEN** 同一 `Worker` 上存在多名观众，且部分观众在扇出途中关闭并复用槽位
- **WHEN** 发布者线程向该 `Worker` 批量投递共享帧任务
- **THEN** 健康观众完整按序收到全部帧，已关闭或槽位复用后的旧代次任务被安全丢弃且其共享负载引用立即释放，不向新连接串流

### Requirement: 高低水位、按 GOP 跳帧恢复与 Tag 部分写入边界保护

HTTP-FLV 慢观众 SHALL 在排队字节超过高水位（软阈值）时进入等待 IDR 状态并丢弃后续未开始发送的旧音视频单元；若队首 Tag/Chunk 已部分写出，MUST 完整写完该单元后再跳过旧组；当积压回落至低水位且到达新真实 IDR 时，MUST 重发当前匹配的音视频配置并从该 IDR 恢复输出，丢弃早于恢复点的音频，保持输出时间线连续。

#### Scenario: AC-06 专测 Tag 部分写入时触发跳帧不截断半包
- **GIVEN** 观众正在发送 `GOP_1` 中的某帧 Tag，且该 Chunk 已向 socket 写出前 `K`（`0 < K < chunk_size`）字节后遭遇 `EAGAIN`，随后积压超过高水位进入 `kWaitingIdr`
- **WHEN** 后续继续到达 `GOP_1` 的剩余 P 帧/音频帧，随后连接恢复可写并到达 `GOP_2` 的真实 IDR
- **THEN** 已开始发送的该 Chunk 剩余字节被完整无损写出（对端 Chunked 与 FLV 解析器均无格式错误），`GOP_1` 中尚未开始发送的后续单元被安全丢弃
- **AND** 紧接着输出的是重发的音视频 Sequence Header 与 `GOP_2` 的 IDR，而非残缺字节

#### Scenario: AC-07 限速观众从可解码 IDR 恢复且时间线单调、配置完整
- **GIVEN** 1 路发布者持续推送包含多个 GOP 与音频帧的流，同时有正常观众 A 与阶段性限速/暂停读取的观众 B
- **WHEN** 观众 B 因短暂卡顿触发高水位跳帧，随后恢复读取使积压降至低水位并迎来新 GOP 的真实 IDR（期间可能伴随一次音频/视频配置更新）
- **THEN** 观众 B 在恢复点先收到最新匹配的音视频 Sequence Header，再从新 IDR 连续接收后续帧，恢复点之前的滞后音频被丢弃，输出 FLV 时间线单调递增或持平且可被标准 FLV 解析器无错解析
- **AND** 正常观众 A 全程无任何丢帧或卡顿

#### Scenario: AC-08 超过硬上限、写超时或长期无 IDR 时明确断开并释放引用
- **GIVEN** 慢观众分别处于三种极端场景：（1）积压突破硬上限 `hard_limit_bytes`；（2）socket 持续不可写达到 `--write-timeout-ms`；（3）处于 `kWaitingIdr` 超过 `max_wait_idr_ms` 仍未收到新 IDR
- **WHEN** 触发上述任一条件
- **THEN** 服务端主动断开该慢观众连接并输出明确的断开原因日志，发布者与其他正常观众不受影响
- **AND** 慢观众断开后，其在途 `PayloadRef` 全部释放，内存池在途计数回落至正常水平

### Requirement: 并发压测、四套预设全量回归与 M1.5 同流复测

M2.1 改动 MUST 通过多线程并发扇出/限速恢复/断开回收压测、四套 CMake 预设全量回归与 `build/server` 独立构建，并在 M1.5 同款实流基线下复测 HTTP-FLV 确认无回归。

#### Scenario: AC-09 多观众并发限速恢复与断开回收压测
- **GIVEN** 1 路发布者高频推送多组 GOP，并发接入正常观众、周期性限速恢复观众与停读断开观众
- **WHEN** 在 `asan-ubsan` 与 `tsan` 下运行并发压测
- **THEN** 全部正常观众无缺帧、限速观众可恢复播放或被明确断开，所有连接结束后订阅数、`in_flight_blocks` 与 `in_flight_bytes` 全部归零，零内存错误与零数据竞争

#### Scenario: AC-10 四套 CMake 预设全量回归与独立构建
- **GIVEN** WSL2 Linux 构建环境
- **WHEN** 执行 `debug`、`release`、`asan-ubsan`、`tsan` 四套预设全量 CTest（含既有 `network_tests`、`rtmp_tests`、`media_tests`、`flv_tests`、`process_lifecycle` 与新增 `pool_slow_reader_tests`）及 `BUILD_TESTING=OFF` 的 `build/server` 独立构建
- **THEN** 全部测试 100% 通过，新增代码零编译器警告

#### Scenario: AC-11 真实 TCP 端到端限速恢复与停读断开进程测试
- **GIVEN** 启动 `streamrelay --rtmp --port 0 --http-port 0`
- **WHEN** 在 `tests/process_test.py` 中模拟 1 路 RTMP 推流 + 1 路正常 HTTP-FLV 观众 + 1 路短暂限速后恢复读取的观众 + 1 路彻底停读的观众
- **THEN** 正常观众全程完整收帧；短暂限速观众跳过旧 GOP 后收到合法的 FLV 续播流；彻底停读观众被服务端明确断开，服务端不崩溃且正常停机

#### Scenario: AC-12 M1.5 同流基线 HTTP-FLV 复测与文档同步
- **GIVEN** M2.1 自动化回归全部通过
- **WHEN** 以 M1.5 同一测试流参数复测 HTTP-FLV（或记录实测对比指标）并更新 `README.md` 与验收记录
- **THEN** 报告明确记录每帧负载分配次数、扇出复制次数、回收延迟、在途占用及与 M1.5 基线的对比结果，并注明未验证项
