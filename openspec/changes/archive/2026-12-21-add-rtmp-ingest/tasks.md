# Tasks

**状态**　Archived（2026-12-21 自动化四套预设回归与 OBS Studio 33.0.3 实机推流互操作已验收并归档）。

每项行为严格按红灯（失败测试与原因确认）→ 最小实现 → 重构回归推进，记录测试名、失败原因、命令与通过证据。开发者验收、归档和 Git 提交不列为自动完成任务。

## 1. 网络层会话解耦与启动契约迁移

- [x] 1.1 AC-15 / AC-16 抽离 `src/net/session.hpp`（`Session` / `ConnectionSink` / `EchoSession`），将 `src/main.cpp` 迁移为 `--rtmp` 与 `READY rtmp://127.0.0.1:<端口>`（默认 1935），移除 `--echo`，保留 `network_tests` 16/16 底层回归。

## 2. RTMP 简单握手与 Chunk 流编解码

- [x] 2.1 AC-01 / AC-02 实现 `src/protocol/rtmp/handshake.*`，通过 `RtmpHandshake.AC01ByteByByteAndMerged` 与 `RtmpHandshake.AC02InvalidVersionRejected`。
- [x] 2.2 AC-03 实现 `src/protocol/rtmp/chunk.*` 核心编解码，通过 `RtmpChunk.AC03InterleavedCsidsAndDynamicChunkSize`（1/2/3 字节 `csid`、多流交错、动态 `Set Chunk Size`、逐字节分段）。
- [x] 2.3 AC-04 补齐扩展时间戳读写与续块延续逻辑，通过 `RtmpChunk.AC04ExtendedTimestampAcrossContinuationChunks`。
- [x] 2.4 AC-05 补齐非法 Chunk Size、控制消息 64 KiB / 媒体消息 2 MiB 上限、活跃 `csid` 上限 64 与 `Abort` 处理，通过 `RtmpChunk.AC05RejectsInvalidChunkSizeOversizeAndHandlesAbort`。

## 3. AMF0 编解码与流键规范化

- [x] 3.1 AC-06 实现 `src/protocol/rtmp/amf0.*` 及最大深度 16 保护，通过 `RtmpAmf0.AC06IndependentBytesAndMalformedRejection`。
- [x] 3.2 AC-10 实现 `src/protocol/rtmp/stream_key.*`，通过 `RtmpStreamKey.AC10NormalizationAndPathRejection`。

## 4. 推流信令状态机、单发布者注册表与媒体接收

- [x] 4.1 AC-07 / AC-08 实现 `src/protocol/rtmp/session.*` 推流信令与越序/非法命令拒绝，通过 `RtmpSession.AC07AC08AC09SignalingMediaAndOutOfOrderRejection`。
- [x] 4.2 AC-09 完善元数据/音频/视频消息接收与 `Acknowledgement` 窗口回报，通过 `RtmpSession.AC07AC08AC09SignalingMediaAndOutOfOrderRejection`。
- [x] 4.3 AC-11 / AC-12 实现 `src/protocol/rtmp/registry.*` 单发布者互斥与代次隔离，通过 `RtmpRegistry.AC11AC12AC13ConflictRepublishOldGenerationAndConcurrency` 及进程集成测试。

## 5. 端到端进程测试、四套预设回归与 OBS 互操作

- [x] 5.1 AC-13 / AC-15 / AC-16 升级 `tests/process_test.py`，覆盖 `--rtmp` 参数校验、旧 `--echo` 拒绝、端口占用、工作线程初始化失败、真实 TCP 握手/发布/同键互斥/断流重推与 2 秒限时停机（5/5 OK）。
- [x] 5.2 AC-13 在 WSL2 Linux 下通过 `debug`、`release`、`asan-ubsan`、`tsan` 四套 CMake 预设（均 26/26 Passed）以及 `BUILD_TESTING=OFF` 的 `build/server` 独立构建与黑盒进程测试（5/5 OK）。
- [x] 5.3 AC-14 独立启动 `./build/server/streamrelay --rtmp --port 1935`，使用 OBS Studio 33.0.3 推送 NVENC H.264 / AAC 流，验证持续稳定收包、第二路同键发布拒绝、日志凭据脱敏与 `SIGINT` 正常停机（详情见下方验证记录）。
- [x] 5.4 已更新 `README.md`、`ROADMAP.md` 与 `CMakeLists.txt`，并通过 `openspec validate` 严格校验与归档。

## 验证记录

**2026-12-21 · StreamRelay M1.2 自动化回归（基于 M1.1 `82506c8`）**

在 WSL2 Ubuntu 环境下依次执行四套预设与独立服务端构建：

```bash
for preset in debug release asan-ubsan tsan; do
    cmake --preset "$preset"
    cmake --build --preset "$preset" --parallel 4
    ctest --preset "$preset"
done
cmake -S . -B build/server -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build/server --parallel 4
python3 tests/process_test.py ./build/server/streamrelay -v
```

- `build/debug`（`g++` Debug）：**26/26 Passed**（0.78s）——含 `network_tests` 16 项、`rtmp_tests` 9 项、`process_lifecycle` 1 项（内部 5 项全通过）。
- `build/release`（`g++` Release）：**26/26 Passed**（0.75s）。
- `build/asan-ubsan`（`clang++` ASan + UBSan）：**26/26 Passed**（1.90s），无内存错误、泄漏或未定义行为。
- `build/tsan`（`clang++` TSan）：**26/26 Passed**（2.04s），多线程注册表抢占与网络停机无数据竞争。
- `build/server`（`BUILD_TESTING=OFF` Release）：独立编译通过，`tests/process_test.py` **5/5 OK**（0.262s）。

**2026-12-21 · AC-14 OBS Studio 实机推流互操作验证（独立于 LiveMesh）**

- **环境与编码参数**：WSL2 Ubuntu 运行 `./build/server/streamrelay --rtmp --port 1935`；Windows 端 **OBS Studio 33.0.3**，自定义 RTMP 服务器 `rtmp://127.0.0.1:1935/live`，推流码带查询参数（`demo?token=<redacted>`）；视频编码器 `硬件 (NVENC, H.264)`、`6000 Kbps`、预设 `P5:慢速 (较高质量)`、`30.00 fps`；音频编码器 `AAC(默认)`、`160 Kbps`。
- **实测结果**：
  - 推流建连并持续稳定传输，OBS 状态栏绿色信号、`0 (0.0%)` 丢帧，服务端日志：`RTMP_PUBLISH_START key=__defaultVhost__/live/demo gen=1`（查询参数已剥离，无凭据泄漏）。
  - 推流期间从另一终端以等价流键发起第二路 RTMP `publish`，服务端日志打印 `RTMP_REJECT duplicate_publisher key=__defaultVhost__/live/demo` 并返回 `NetStream.Publish.BadName`，原 OBS 推流全程不断线。
  - OBS 停止直播后服务端打印 `RTMP_PUBLISH_STOP key=__defaultVhost__/live/demo gen=1 audio=21457 video=13734 data=1 bytes=343608372`；随后 `Ctrl+C`（`SIGINT`）输出 `DRAINING` 并正常退出。
- **未单独实机复测项**：本次 OBS 手动会话在停推后直接退出进程，未在 OBS 中另起 `gen=2` 重推；断流重推与旧代次隔离已由真实 TCP 黑盒集成测试 `test_ac11_ac12_publish_conflict_republish_and_shutdown` 及 `RtmpRegistry` 单元测试覆盖，并将在 M1.5 真实单路完整验收中随播放器一并复测。
