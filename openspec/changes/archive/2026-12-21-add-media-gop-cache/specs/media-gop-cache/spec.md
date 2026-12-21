# media-gop-cache Specification

## Purpose

定义 StreamRelay 媒体层如何手写解析 H.264 与 AAC 原始音视频负载、构造只读共享的 `MediaPacket`、维护有界 GOP 缓存与可解码起点，并支持热流中途订阅的无缝衔接、冷流限时等待及多代次并发安全，为 HTTP-FLV 与 HLS 出口提供可靠媒体源。

## ADDED Requirements

### Requirement: 手写解析 H.264 AVC 配置与长度前缀 NALU 并识别真实 IDR

媒体层 SHALL 手写解析 FLV/RTMP VideoTag 负载（CodecID = `7` AVC）：对 `AVCPacketType = 0`（`AVCDecoderConfigurationRecord`）显式校验版本号、长度字段宽度（`nalu_length_size` ∈ `{1, 2, 4}`）及至少一套有效 SPS 与 PPS；对 `AVCPacketType = 1` 按当前 `nalu_length_size` 逐个校验 NALU 长度与剩余字节，仅当负载中实际存在 NALU Type `5`（IDR Slice）时才标记 `is_idr = true`（不得仅凭外层 FrameType 判定），并按有符号 24 位整数解析 `CompositionTime`（`cts_ms`）计算 `pts_ms = dts_ms + cts_ms`。

#### Scenario: AC-01 H.264 AVCDecoderConfigurationRecord 解析与畸形拒绝
- **GIVEN** 独立构造的合法 `AVCDecoderConfigurationRecord` 字节样本（含 4 字节 NALU 长度宽度、1 组 SPS 与 1 组 PPS）以及畸形样本（版本号非 `1`、缺少 SPS 或 PPS、截断长度、非 AVC 编码 ID）
- **WHEN** 解包器分别解析上述视频配置样本
- **THEN** 合法样本生成 `Track::kVideo`、`PacketKind::kSequenceHeader` 的只读 `MediaPacket`，并准确提取 SPS、PPS 字节及 `nalu_length_size`
- **AND** 所有畸形样本均返回明确解析错误，不产生越界读取或污染已保存的有效视频配置

#### Scenario: AC-02 H.264 NALU 逐包校验、真实 IDR 判定与有符号 CTS 计算
- **GIVEN** 有效视频配置已加载，构造四类独立视频帧样本：（1）外层标为 Keyframe 且内部含 `SEI + IDR(type 5)`；（2）外层标为 Keyframe 但内部仅有 `SPS/PPS` 或非 IDR 切片（type 1）；（3）带正/负有符号 24 位 `CompositionTime` 的非关键帧；（4）NALU 长度超出剩余负载的截断帧
- **WHEN** 解包器分别解析上述视频帧
- **THEN** 样本（1）输出 `is_idr = true`，样本（2）输出 `is_idr = false`（不误判为随机访问点），样本（3）正确还原正负 `cts_ms` 并满足 `pts_ms == dts_ms + cts_ms`
- **AND** 样本（4）返回明确解析错误，不发生缓冲区越界

### Requirement: 手写解析 AAC 配置、裸帧、元数据与 64 位时间戳展开

媒体层 SHALL 手写解析 FLV/RTMP AudioTag 负载（SoundFormat = `10` AAC）：对 `AACPacketType = 0` 解析并校验至少 2 字节的 `AudioSpecificConfig`（含 AudioObjectType、采样率索引与声道配置）；对 `AACPacketType = 1` 提取裸 AAC 帧；独立保存 `@setDataFrame`/`onMetaData` 原始元数据；并将 32 位 RTMP 毫秒时间戳平滑展开为 64 位递增毫秒时间戳。

#### Scenario: AC-03 AAC AudioSpecificConfig 与裸帧解析
- **GIVEN** 独立构造的合法 AAC Sequence Header（例如 LC-AAC 48 kHz 立体声）与裸 AAC 帧样本，以及截断配置（不足 2 字节）、非法采样率索引（`0x0F` 且无显式采样率）和非 AAC 编码样本
- **WHEN** 解包器分别解析上述音频样本
- **THEN** 合法配置生成 `Track::kAudio`、`PacketKind::kSequenceHeader` 的只读 `MediaPacket` 并提取采样率与声道数；合法裸帧生成 `PacketKind::kMediaFrame` 帧包
- **AND** 所有非法或不支持的音频样本均返回明确错误，不崩溃或污染有效音频配置

#### Scenario: AC-04 32 位时间戳回绕展开与元数据保存
- **GIVEN** 一组按序到达的媒体消息，其 32 位时间戳依次跨越回绕边界（如 `0xFFFFFE00`、`0xFFFFFFF0`、`0x00000010`、`0x00000038`），以及一条 `@setDataFrame` / `onMetaData` 数据消息
- **WHEN** 解包器处理该消息序列
- **THEN** 展开后的 `dts_ms` 保持严格单调递增（跨回绕增量分别与原始 32 位差值一致），不触发时间线断裂误判
- **AND** 元数据独立保存为只读 `Track::kData`、`PacketKind::kMetadata` 包，可被后续订阅获取

### Requirement: 只读共享 MediaPacket 零复制扇出

所有进入缓存与订阅分发的 `MediaPacket` SHALL 持有不可变共享负载指针；同一帧在 GOP 缓存与多名订阅者之间分发时不得按订阅者数量复制原始媒体负载字节，且在最后一位持有者释放后自动回收。

#### Scenario: AC-05 多订阅者共享同一只读媒体负载
- **GIVEN** 一路活跃流已缓存当前 GOP，并同时有 3 位订阅者在线接收实时帧
- **WHEN** 发布者写入新的视频帧与音频帧并扇出给全部订阅者
- **THEN** GOP 缓存与 3 位订阅者收到的 `MediaPacket` 指向完全相同的底层只读负载地址，不按人数复制负载字节
- **AND** 断开部分或全部订阅者后引用计数正常回落，在 ASan/UBSan 下无悬垂引用或内存泄漏

### Requirement: 维护前闭后开 GOP 缓存、上限保护与热流无缝中途加入

每路流 SHALL 维护最新元数据、当前音视频配置、最近 1 个已闭合完整 GOP（前闭后开 `[IDR_prev, IDR_curr)`）与当前正在增长的 GOP。新订阅加入热流时 MUST 原子取得配置与当前 GOP 快照（至末包序号 `N`）并登记从 `N+1` 起接收实时帧，确保无丢包、无重复。缓存 MUST 受总字节数与时长上限约束：超限时优先释放已闭合完整 GOP；当前组自身超限时整组失效并等待下一个 IDR，禁止截断当前组头部后继续提供不可解码首帧。

#### Scenario: AC-06 GOP 边界划分与已闭合组替换
- **GIVEN** 发布者依次写入视频配置、音频配置、第一组帧（`IDR_1` 及其后 P 帧和音频帧）、第二组帧（`IDR_2` 及其后帧）以及第三组帧（`IDR_3` 及其后帧）
- **WHEN** 检查每一步之后的缓存状态
- **THEN** `IDR_2` 到达后，`[IDR_1, IDR_2)` 封存为已闭合完整 GOP，`[IDR_2, ...)` 成为当前 GOP；`IDR_3` 到达后，已闭合完整 GOP 替换为 `[IDR_2, IDR_3)`，旧的 `[IDR_1, IDR_2)` 被释放
- **AND** 组内每包序号严格递增且顺序与输入一致

#### Scenario: AC-07 热流中途订阅原子快照与实时无损衔接
- **GIVEN** 一路热流已有元数据、视频配置、音频配置，且当前 GOP 已缓存从 `IDR_2` 到包序号 `N` 的音视频帧
- **WHEN** 新订阅者在流持续写入 `N+1, N+2, ...` 的过程中加入该流
- **THEN** 订阅者按序收到：最新元数据 → 当前视频配置与音频配置 → 当前 GOP 中从 `IDR_2` 到 `N` 的全部帧 → 实时帧 `N+1, N+2, ...`
- **AND** 快照与实时队列交界处无缺包、无重复包、无乱序

#### Scenario: AC-08 冷流无可用起点时的限时等待与超时终止
- **GIVEN** 一路流刚刚发布，尚未收到视频配置或尚未收到首个真实 IDR
- **WHEN** 订阅者 A 与 B 以有限等待超时加入该流：一次测试中在超时前发布者送达有效视频配置与首个 IDR；另一次测试中直至超时仍未送达可解码起点
- **THEN** 前一次测试中订阅者立即被唤醒，收到配置与首个 IDR 并转入实时接收
- **AND** 后一次测试中等待超时返回明确超时结果并自动注销该等待订阅，不阻塞发布者或其他流

#### Scenario: AC-09 缓存字节数与时长上限保护
- **GIVEN** 为测试流配置较小的字节数上限（如 `64 KiB`）与时长上限（如 `2000 ms`），先写入完整的 `GOP_1` 与正在增长的 `GOP_2`
- **WHEN** 持续追加非 IDR 帧使总缓存超过字节数上限或时长上限
- **THEN** 缓存首先淘汰已闭合的 `GOP_1` 以腾出空间；若仅剩 `GOP_2` 仍超过字节数或时长上限，则整组废弃 `GOP_2`（不保留断头残组）
- **AND** 废弃后新订阅进入等待下一个 IDR 状态，直至新的真实 IDR 到达后恢复热流缓存

### Requirement: 异常变更废弃不兼容缓存、代次隔离与 RTMP 桥接并发安全

当发生编码配置切换（SPS/PPS 或 AAC 配置内容变化）、时间线断裂（展开后 DTS 严格回退或单步正向跳变超过阈值）或同流键重新发布（新 `stream_generation`）时，媒体层 SHALL 废弃不兼容的旧缓存。迟到的旧代次媒体写入或停流通知 MUST 被忽略。媒体层与 RTMP 接入桥接在多线程并发读写、订阅、退订和停机时 MUST 保持线程与内存安全。

#### Scenario: AC-10 配置切换、时间线断裂、重新发布与旧代次隔离
- **GIVEN** 一路热流已以代次 `G1` 建立可解码 GOP 缓存
- **WHEN** 分别触发：（1）新的 SPS/PPS 或 AAC 配置字节与当前配置不同；（2）帧 DTS 严格回退或正向跳变超过 `10000 ms`；（3）原发布者断开后新发布者以代次 `G2 > G1` 推流，且随后注入来自 `G1` 的迟到媒体包与迟到停流通知
- **THEN** 场景（1）与（2）立即废弃不兼容旧缓存并等待下一真实 IDR，新配置生效；场景（3）以 `G2` 开启干净缓存
- **AND** 所有来自 `G1` 的迟到媒体写入与迟到停流通知均被忽略，不污染或关闭 `G2` 的流状态

#### Scenario: AC-11 RTMP 推流桥接与发布结束通知
- **GIVEN** `RtmpSession` 与 `StreamHub` 通过装配回调桥接运行
- **WHEN** 客户端完成 RTMP 推流握手与 `publish`，依次发送 `onMetaData`、H.264 配置、AAC 配置、真实 IDR 与后续音视频帧，随后断开推流连接
- **THEN** `StreamHub` 对应规范化流键与代次立即具备热流缓存，订阅者可完整取得配置与帧序列
- **AND** RTMP 推流断开后，现有订阅者收到明确的流结束通知，且后续同流键重新发布可正常建立新代次热流

#### Scenario: AC-12 多线程并发安全与四套预设全量回归
- **GIVEN** 多线程并发向 `StreamHub` 推送多路流、并发加入/退订热流与冷流等待订阅、并发触发超时与重新发布
- **WHEN** 在 WSL2 Linux 下分别执行 `debug`、`release`、`asan-ubsan` 与 `tsan` 四套 CMake 预设测试（含 M1.1 `network_tests`、M1.2 `rtmp_tests`、`media_tests` 与 `process_lifecycle`）
- **THEN** 四套预设全部测试通过，ASan/UBSan 无内存错误或泄漏，TSan 无数据竞争
