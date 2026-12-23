# Delta for http-flv-playback

## MODIFIED Requirements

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
