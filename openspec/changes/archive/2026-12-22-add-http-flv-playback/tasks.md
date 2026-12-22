# Tasks

**状态**　Archived（开发者已验收通过，WSL2 四套预设 43/43 与 `build/server` 6/6 全绿）。

每项行为严格按红灯（失败测试与原因确认）→ 最小实现 → 重构回归推进，记录测试名、失败原因、命令与通过证据。开发者验收、归档和 Git 提交不列为自动完成任务。

## 1. FLV 与 HTTP Chunked 封装及请求解析

- [x] 1.1 AC-01 / AC-02 实现 `src/protocol/flv/muxer.hpp/.cpp`，编写独立字节样本测试并验证 FLV Header、Script/Video/Audio Tag、32 位扩展时间戳、`PreviousTagSize` 与 HTTP Chunked 编解码及短写续传。
- [x] 1.2 AC-03 / AC-04 实现 `src/protocol/flv/http_session.hpp/.cpp` 的 `HttpRequestParser`，验证逐字节分段、粘包、`OPTIONS` 预检、流键等价规范化、非法方法/路径穿越/超长头 `400` 与 `404` 语义。

## 2. StreamHub 非阻塞异步订阅与网络层跨线程投递

- [x] 2.1 AC-05 / AC-06 / AC-09 在 `src/media/stream_hub.*` 新增 `subscribe_async` 与超时清理逻辑（`kNotFound`、`kWaiting`、`kSubscribed`、`kTimeout`、`kStreamEnded`），确保不阻塞 Reactor 事件线程。
- [x] 2.2 AC-07 / AC-08 / AC-13 / AC-14 扩展 `src/net/` 支持双监听（RTMP + HTTP-FLV）、`Worker` 跨线程定向投递（带 `ConnectionId` 代次校验）、发送完成关闭、`2 MiB` 播放队列硬上限与拉流态读空闲豁免，保留 `network_tests` 16/16 回归。

## 3. HTTP-FLV 会话装配与端到端进程测试

- [x] 3.1 AC-05 / AC-06 / AC-09 完成 `HttpFlvSession` 与 `src/main.cpp`、`CMakeLists.txt` 装配，在 `tests/flv_test.cpp` 验证热流衔接、冷流等待就绪/超时 `504` 与断流 `0\r\n\r\n` 收尾。
- [x] 3.2 AC-07 / AC-10 / AC-11 / AC-13 / AC-14 升级 `tests/process_test.py` 覆盖 `--http-port` 参数校验、双端口 `READY`、真实 TCP RTMP→HTTP-FLV 拉流、慢观众停读隔离与重推隔离，并补齐多线程并发扇出/慢读压测。

## 4. 全量回归与对接文档

- [x] 4.1 AC-10 在 WSL2 Linux 下通过 `debug`（43/43，2.91s）、`release`（43/43，2.93s）、`asan-ubsan`（43/43，4.95s）、`tsan`（43/43，4.84s）四套 CMake 预设全量 CTest 及 `BUILD_TESTING=OFF` 的 `build/server` 独立构建（`process_test.py` 6/6 OK，2.015s）。
- [x] 4.2 AC-12 更新 `README.md` 写明启动参数、推拉流地址对应样例、支持编码及 `404`/`504`/重复发布/断流行为，并通过 `openspec validate add-http-flv-playback --strict` 严格校验。

## 验证记录

- `debug`：`43/43` 通过（`2.91 s`），无新增告警。
- `release`：`43/43` 通过（`2.93 s`），无新增告警。
- `asan-ubsan`：`43/43` 通过（`4.95 s`），零 Sanitizer 报错，`connection.hpp:36` 告警已清理。
- `tsan`：`43/43` 通过（`4.84 s`），零数据竞争。
- `build/server`（`BUILD_TESTING=OFF`，`Release`）：`python3 tests/process_test.py ./build/server/streamrelay -v` `6/6 OK`（`2.015 s`）。
- 回归修复记录：
  - `tests/process_test.py`：`test_ac05_ac07_ac09_http_flv_playback_and_slow_reader_isolation` 原帧量 `29 × 4 KiB` 被 WSL2 回环接收缓冲区吸收，未触发 `CLOSE `；已增加连接前 `rcvbuf=4096` 并提升至 `99 × 32 KiB`，同时非阻塞持续排空 `healthy` 客户端。
  - `src/net/worker.cpp`：`Worker::Worker()` 原先在成员初始化列表提前分配 `dispatch_`，在 `RLIMIT_NOFILE=24` 抛 `EMFILE` 展开时触发 `clang++` + `libstdc++` `asan-ubsan` 的 `shared_ptr_base.h:1071` `vptr` 报错；已延后到 `poller_`、`wake_`、`timer_` 创建及 `epoll_ctl` 注册全部成功后分配。
  - `src/net/connection.hpp`：将隐式删除的 `Connection& operator=(Connection&&) noexcept = default;` 改为 `= delete;`，消除 Clang 告警。
