# C4.3：已授权 RTC 端点间的 RTCP 转发

## Why

当前 RTC 入口只转发发布者的 RTP。接收端即使知道缺了哪个包，也不能请求补包或关键帧；发布端不了解接收质量，订阅端也拿不到不同媒体时钟之间的关系。需要一个与业务身份无关的反馈通道。

## What Changes

- 使用既有 UDP 端口及端点授权，支持精简的 SR、RR、Generic NACK、PLI。转发决策以当前流、端点、方向和媒体 SSRC 为准。
- 发送端重传原 RTP；媒体服务只负责有界转发、限速和生命周期隔离，不保存可重传负载。单独提供仅在回环使用的损伤测试工具。
- 不改票据、控制 API、端口配置或 RTP 格式，不实现 SDP、RTX、完整 RTCP 协商、编解码或混流。

## Capabilities

### Modified Capabilities

- `rtp-sfu-forwarding`：在既有 RTP 授权与转发之上增加 [AC-RTC-14～17](specs/rtp-sfu-forwarding/spec.md)。

## Impact

- `src/rtc/`、测试、工具、构建清单及公开接入文档。独立验证不用下游服务。
- 对接 LiveMesh C4.3 `add-client-rtc-weak-network-sync`。基线 StreamRelay `c68c8f3` 与 LiveMesh `9a23949` 不支持反馈；先升级媒体服务，再升级两端客户端。旧端可继续使用原 RTP；新旧混用不承诺弱网效果。

## Confirmation

2026-12-26：双仓变更均已通过 `validate --strict`，开发者已集中确认 AC-RTC-14～17 与 LiveMesh AC-161～168 的范围、关键设计和验证标准，不代表技术验证或验收。
