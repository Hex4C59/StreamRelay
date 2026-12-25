# Proposal: 最小 RTP/SFU 媒体转发（StreamRelay）

## 背景与目标

LiveMesh 的 M1.5 麦位业务已验收，但 `adapters.StreamRelay` 的 `SupportsRTC()` 恒为 `false`，`RequestMic` 返回 `MicDenied`；C4 多人连麦所依赖的外部 RTC 能力缺失。StreamRelay 已有 RTMP 输入、HTTP-FLV/HLS 输出与可选媒体访问控制，但尚无多路实时转发。

本变更在 StreamRelay 增加可选的**最小 RTP/SFU 转发**（`--rtc-port`）：按不透明票据区分 `rtc_publish` / `rtc_listen` 用途，在 UDP 端点上接收 RFC 3550 RTP 包，并按内部流键把发布端 RTP 包无转码、无混流地扇出给同键订阅端。控制接口新增活动会话状态查询，使下游可确认真实 RTP 流而非仅发地址；撤销票据立即停止该端点的收发。

## 现状（已核对）

- `src/access/control.hpp/.cpp` 的 `GrantStore` 已在锁内完成票据校验、连接登记与撤销断流（`register_grant`、`authorize`、`detach`、`revoke`、`sweep_expired`），`ControlServer` 提供 `/control/v1/grants` 与 `/control/v1/grants/revoke`。
- `Purpose` 现为 `kPublish` / `kWatch` / `kRelay`，控制接口通过 `purpose` 字符串严格区分用途。
- `net/session.hpp` 的 `SessionContext::post_task` 与 `ConnectionWriter::close_now` 是跨线程关闭连接的既有机制。
- `src/net/server.cpp` 的 `serve()` 负责监听、控制服务器与停机；`src/main.cpp` 用 `parse_int_in_range` 解析端口并以非零状态报告配置错误。
- 当前仅链接 `Threads` 与 GoogleTest，不引入 OpenSSL / libwebrtc / FFmpeg。

## 范围

- 新增 `src/rtc/`（含 `AGENTS.md`）：RTP 固定头与边界校验、单 UDP socket 的会话与发布/订阅表、有界缓冲与扇出、空闲超时与过期扫掠；票据撤销时经 `AsyncPostTaskFn` 立即清除会话。
- `Purpose` 增加 `kRtcPublish` / `kRtcListen`（控制接口 `rtc_publish` / `rtc_listen`），与既有用途严格隔离。
- `GET /control/v1/rtc/sessions?stream_key=...` 返回活动发布/订阅数、真实 RTP 计数与流代次。
- `--rtc-port <port>` 配合 `--control-port`/`--control-token` 启用，绑定 `--listen` 指定的 IPv4；未启用时无 UDP 监听、既有行为不变。
- 新增 `tools/rtc_peer.py` 测试对端、`tests/rtc_test.cpp` 与 `tests/rtc_process_test.py`，纳入四套构建预设。
- 同步 `README.md`、`ARCHITECTURE.md`、`ROADMAP.md` 与各级 `AGENTS.md`。

## 非目标

- 不实现 ICE、DTLS、SRTP、SDP Offer/Answer、STUN/TURN 或 WebRTC 网关，不引入 `libwebrtc`。
- 不做混流、转码、录制、HLS/FLV 互换或媒体节点调度。
- 不持久化票据；StreamRelay 重启后票据失效，由控制面重新签发。
- 不实现业务房间/席位模型；不依赖 LiveMesh 源码、数据库或在线状态。

## 受影响能力

- `media-access-control` 的增量行为；新增 `rtp-sfu-forwarding` 能力。
- 下游 LiveMesh 变更 `add-streamrelay-rtc-mic`。

## 验收编号

- `AC-RTC-01` 可选启用与配置边界：仅当 `--rtc-port` 与 `--control-port`/`--control-token` 同时提供时监听 UDP；端口冲突或单独提供 `--rtc-port` 时非零退出且不报就绪；未启用时既有行为不变。
- `AC-RTC-02` 票据用途与流键隔离：UDP 入口 `HELLO <stream_key> <token>` 绑定票据；无票据、伪造、过期、错用途、错流键均被拒且不产生会话；`rtc_publish`/`rtc_listen` 不可与 `publish`/`watch`/`relay` 互用。
- `AC-RTC-03` 真实 RTP 校验与扇出：仅接受合法 RFC 3550 包（支持 PT 96 H.264、PT 97 AAC、CSRC/扩展/padding 边界校验）；仅当发布端真实发出 RTP 后才计入就绪；同键订阅端收到完整原始 RTP 包，无转码、无逐包整帧复制阻塞。
- `AC-RTC-04` 撤销与到期断流：撤销 `rtc_publish` 关闭该发布端并停止扇出；撤销 `rtc_listen` 仅关闭对应订阅端；过期票据扫描同样断开端点；旧端点重发 RTP 被拒且不影响其他会话。
- `AC-RTC-05` 状态查询与脱敏：`GET /control/v1/rtc/sessions` 按流键返回发布/订阅数、真实 RTP 计数与代次；日志、响应与测试输出不含票据原文。
- `AC-RTC-06` 全量回归：Linux 四套预设（Debug / Release / ASan+UBSan / TSan）构建与 CTest 全量通过，含新增单元与真实 UDP 进程测试。
