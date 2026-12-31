# Proposal

## Why

StreamRelay P1 要补齐 [M1.5 的 HTTP-FLV 热流首帧缺口](../../../docs/m1.5-acceptance.md)。VLC 3.0.24 在 `network-caching=300` 下 30 次中有 5 次首帧超过 1.3 秒，P95 为 1354.45 ms，超过 500 ms 目标，flv.js 同轮为 61.70 ms。

## What Changes

- 固定 OBS 推流、同机回环、播放器参数与计时点。对优化前后版本分别做 VLC 和 flv.js 各 30 次真实播放，分别判定首帧送显 P95 ≤ 500 ms。超时与失败保留在分母中。
- 单独复测在关键帧刚到达时加入的情况，核对初始数据量、首帧内容、距直播最新画面的差距和发送开销，解释慢样本的来源。
- 明确只有一个 IDR 时的立即起播行为。仍从最新 IDR 开始，按原序接上实时包，禁止通过回放上一组、填充无效数据、降低缓冲参数或剔除慢样本达标。
- 复核冷启动、连续播放、重连、断流重推和慢读隔离。保留历史验收数据，新增独立的前后对照结果。

## Capabilities

### New Capabilities

无。

### Modified Capabilities

- `single-stream-acceptance` 明确热流首帧判定、关键帧附近的独立复测和对照报告要求。
- `http-flv-playback` 明确当前 GOP 极短时的首批输出、完整性和资源边界。

## Impact

- 复用 `tools/vlc_probe.py`、`tools/flvjs_probe.html`、`tools/m15_report.py` 与现有媒体、FLV、进程测试。通过对照数据定位瓶颈后，修正范围限于 HTTP-FLV 起播链路。媒体缓存和订阅的现行契约保持不变。
- 使用现有 Linux Release 服务、OBS、VLC 和 Chrome + flv.js。测试工具只在验收环境运行。无需新增服务端依赖、启动参数、URL 参数或客户端特判。
- 本轮不承担跨机客户端接入验收、HLS 容量、TLS 回源调优或 LiveMesh 联调。冷启动和首次回源单列，不适用热流目标。
