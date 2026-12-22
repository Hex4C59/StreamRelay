# Design

## Context

[StreamRelay M1.3](../../../openspec/changes/archive/2026-12-21-add-media-gop-cache/tasks.md#验证记录)（`a9df91b`）已完成 `streamrelay_media`（`MediaPacket`、`MediaDemuxer`、`GopCache`、`StreamHub`）并与 `RtmpSession` 桥接。当前 `src/net/server.*` 仅监听单个端口，且 `Worker` 没有供外部线程按 `ConnectionId` 投递出站数据的接口。

按 `AGENTS.md` 目录职责约束：
- `src/net/` 只管监听、epoll、Buffer、定时器与跨线程定向投递，**不得**理解 HTTP/FLV/RTMP 或流键。
- `src/protocol/flv/` 负责 HTTP 请求解析、FLV Header/Tag/PreviousTagSize 封装、Chunked 封装与发送边界，**不得**决定回源或修改共享 `MediaPacket`。

## Goals / Non-Goals

- **Goals**
  - 手写 HTTP/1.1 请求解析、FLV Header/Tag/PreviousTagSize 与 Chunked 编码。
  - 确保任何时候不阻塞 Reactor 线程：冷流等待采用异步回调 + 定时到期清理；发布者线程向观众线程发送数据经 `Worker` 队列 + `eventfd` 唤醒 + `ConnectionId` 代次校验。
  - 确保慢观众触发发送队列硬上限或写超时时仅断开该观众连接，不影响发布者和其他正常观众。
  - 双监听（RTMP + HTTP-FLV）共用同一组 `Worker` 线程池与 2 秒限时停机。
- **Non-Goals**
  - 本阶段不做 VLC/flv.js 实机播放验收（M1.5）、有界内存池与 GOP 跳帧慢读恢复（M2.1）、HLS 切片（M2.2）。

## Decisions

### 1. 文件组织（`src/protocol/flv/`）

| 文件 | 职责 |
| --- | --- |
| `src/protocol/flv/muxer.hpp/.cpp` | `encode_flv_header`、`encode_flv_tag`（11B Header + 负载 + 4B PreviousTagSize）、`encode_http_chunk`、`encode_http_chunk_terminator`、`build_http_flv_response_headers` |
| `src/protocol/flv/http_session.hpp/.cpp` | `HttpRequestParser`（最小 HTTP/1.1 GET/OPTIONS 解析，8 KiB 头上限，分段容忍）、`HttpFlvSession`（实现 `streamrelay::Session`，关联流键、异步订阅生命周期、首包 HTTP/FLV 头封装、流结束 `0\r\n\r\n`） |

### 2. 双监听与会话工厂（`src/net/`）

- `Options` 增加 `std::uint16_t http_port = 0;`（当启用双监听时，在 `serve()` 中绑定第二个非阻塞监听 fd）。
- 为区分 accept 到的是 RTMP 连接还是 HTTP-FLV 连接，在 `Worker::submit(Fd client, std::uint8_t listener_kind)` 中携带监听类型（0 = RTMP，1 = HTTP-FLV），`Worker` 持有 `std::vector<SessionFactory>`（默认 1 个时完全兼容既有单监听测试）。
- `serve()` 仅在两个监听 fd 均绑定成功且全部 `Worker` 就绪后，才向 stdout 打印唯一一行 `READY` 就绪行，依次输出 RTMP 与 HTTP-FLV 的实际监听回环地址。

### 3. 跨线程定向投递与发送队列硬上限

- 在 `src/net/connection.hpp` 的发送队列（`Buffer`）上保持默认上限 `256 KiB` 兼容网络层单测，并允许按监听/会话设置更高硬上限（HTTP-FLV 观众连接默认硬上限 `2 MiB`，避免 6000 Kbps OBS 视频的大 IDR 帧快照瞬间触发误断）。
- 在 `Inbox` 增加 `PostDataTask{ConnectionId id; std::string data; bool close_after;}`，`Worker` 收到后：
  1. 校验 `ConnectionId` 的槽位与代次；若已失效则直接丢弃（保护 fd 复用）。
  2. 尝试追加到对应连接发送队列并立即非阻塞 `send()`；遇 `EAGAIN` 则订阅 `EPOLLOUT` 并武装 `write_timeout_ms`。
  3. 若队列超过硬上限或写超时，立即关闭该连接并触发 `Session::on_close()` 注销 `StreamHub` 订阅。
  4. 若 `close_after == true`（如流正常结束的 `0\r\n\r\n` 或 `404`/`504` 响应），标记 `closing_after_flush`，队列写空后关闭连接。
- 播放连接的空闲超时：HTTP-FLV 是单向拉流，客户端发完 `GET` 后通常不再发数据；在成功建立订阅并进入流式发送后，豁免读空闲超时（仅受写超时和硬上限约束），避免观众正常看 30 秒后被 `idle_timeout_ms` 误踢。

### 4. 非阻塞冷流等待（`src/media/stream_hub.*`）

- 新增 `subscribe_async(stream_key, on_ready, on_packet, on_end, wait_timeout)`：
  - 若流不存在且无活跃发布者，立即返回 `kNotFound`（HTTP 层回 `404 Not Found`）。
  - 若流处于活跃发布中且已就绪，立即原子取出快照、登记订阅者并调用 `on_ready` + 交付快照包。
  - 若流处于活跃发布中但尚未就绪（无视频配置或无 IDR），将等待者登记进 `waiters_` 队列并立即返回 `kWaiting`（不阻塞）。待首个可解码起点到达时在发布路径上触发 `on_ready`；若超出 `wait_timeout`（由 `StreamHub::sweep_expired_waiters()` 定期清理），移除等待者并回调 `kTimeout`（HTTP 层回 `504 Gateway Timeout`）。

### 5. HTTP-FLV 播放路径与 RTMP 流键映射

- RTMP 应用 `live`、流名 `demo`（可带查询参数 `?token=...`）与 HTTP 请求路径 `/live/demo.flv`（可带查询参数 `?token=...`）均规范化到相同的流键 `(__defaultVhost__, live, demo)`。

## Verification Plan

1. **单元测试（`tests/flv_test.cpp`，CTest `flv_tests`）**：
   - 独立字节样本校验 FLV Header、`Script`/`Video`/`Audio` Tag、32 位扩展时间戳与 `PreviousTagSize`（AC-01）。
   - HTTP Chunked 编码与模拟短写/EAGAIN 续传（AC-02）。
   - HTTP 请求解析分段、粘包、OPTIONS 预检、非法方法/路径/超长头拒绝（AC-03、AC-04）。
   - `HttpFlvSession` 与 `StreamHub` 热流中途衔接、冷流非阻塞等待就绪与超时 `504`、流结束 `0\r\n\r\n` 与重推新流隔离（AC-05、AC-06、AC-09）。
2. **进程级黑盒集成测试（`tests/process_test.py`）**：
   - 升级验证 `--http-port` 参数校验、端口占用 Fail-Fast、双端口 `READY` 行与停机重启（AC-13、AC-14）。
   - 真实 TCP 端到端测试：RTMP 推流 → HTTP-FLV 拉流校验字节头与 Tag、慢观众停读断开而正常观众与发布者持续收发、断流 `0\r\n\r\n` 与重推隔离（AC-05、AC-07、AC-09、AC-10）。
3. **四套预设回归**：
   - WSL2 Linux 下运行 `debug`、`release`、`asan-ubsan`、`tsan` 全量 CTest 及 `BUILD_TESTING=OFF` 的 `build/server` 独立构建。
