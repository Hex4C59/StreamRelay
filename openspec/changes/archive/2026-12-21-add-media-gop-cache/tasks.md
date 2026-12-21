# Tasks

**状态**　Archived（2026-12-21 WSL2 四套预设 37/37 全量通过与 `build/server` 独立构建 5/5 OK，已验收并归档）。

每项行为严格按红灯（失败测试与原因确认）→ 最小实现 → 重构回归推进，记录测试名、失败原因、命令与通过证据。开发者验收、归档和 Git 提交不列为自动完成任务。

## 1. 媒体数据结构与 H.264 / AAC 解包器

- [x] 1.1 AC-01 / AC-02 定义 `src/media/packet.hpp` 与 `src/media/codec.hpp/.cpp` 的 H.264 解析逻辑，通过 `MediaCodec.AC01AvcConfigParseAndMalformedRejection` 与 `MediaCodec.AC02NaluValidationRealIdrAndSignedCts`。
- [x] 1.2 AC-03 / AC-04 补齐 AAC `AudioSpecificConfig` 与裸帧解析、元数据独立保存及 32 位时间戳回绕展开（`TimestampUnwrapper`），通过 `MediaCodec.AC03AacConfigAndRawFrames` 与 `MediaCodec.AC04TimestampWraparoundAndMetadata`。

## 2. 有界 GOP 缓存与失效策略

- [x] 2.1 AC-05 / AC-06 实现 `src/media/gop_cache.hpp/.cpp`，通过 `MediaGopCache.AC05AC06ZeroCopySharedPayloadAndGopBoundaries`。
- [x] 2.2 AC-09 / AC-10 补齐字节数与时长上限保护（先淘汰已闭合组、当前组超限整组废弃等待下一 IDR）、配置切换检测与时间线断裂废弃缓存逻辑，通过 `MediaGopCache.AC09CacheByteAndDurationLimits` 与 `MediaStreamHub.AC10ConfigSwitchDiscontinuityRepublishAndOldGenIsolation`。

## 3. StreamHub 中途订阅、冷流限时等待与代次隔离

- [x] 3.1 AC-07 / AC-08 实现 `src/media/stream_hub.hpp/.cpp`，通过 `MediaStreamHub.AC07MidStreamSnapshotToLiveSeamlessHandoff` 与 `MediaStreamHub.AC08ColdStreamTimedWaitWakeupAndTimeout`。
- [x] 3.2 AC-10 / AC-12 完善同流键重新发布与旧代次媒体/停流隔离，通过 `MediaStreamHub.AC12ConcurrentPublishSubscribeUnsubscribeStress`。

## 4. RTMP 推流桥接、构建装配与全量回归

- [x] 4.1 AC-11 在 `src/protocol/rtmp/session.*` 增加轻量发布生命周期回调，在 `src/main.cpp` 与 `CMakeLists.txt` 装配 `streamrelay_media` 与 `StreamHub`，通过 `MediaRtmpBridge.AC11RtmpSessionToStreamHubAndPublishStopNotification`。
- [x] 4.2 AC-12 在 WSL2 Linux 下通过 `debug`、`release`、`asan-ubsan`、`tsan` 四套 CMake 预设（均 37/37 Passed）以及 `BUILD_TESTING=OFF` 的 `build/server` 独立构建与黑盒进程测试（5/5 OK）。
- [x] 4.3 已更新 `README.md` 与 `CMakeLists.txt`，并通过 `openspec validate add-media-gop-cache --strict` 严格校验。

## 验证记录

**2026-12-21 · StreamRelay M1.3 全量回归（基于 M1.2 `467e1df`）**

在 WSL2 Ubuntu 环境下依次执行四套预设与独立服务端构建：

```bash
for preset in debug release asan-ubsan tsan; do
    cmake --preset "$preset" &&
    cmake --build --preset "$preset" --parallel 4 &&
    ctest --preset "$preset" --output-on-failure || break
done
cmake -S . -B build/server -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release &&
cmake --build build/server --parallel 4 &&
python3 tests/process_test.py ./build/server/streamrelay -v
```

- `build/debug`（`g++` Debug）：**37/37 Passed**（1.07s）——含 `network_tests` 16 项、`rtmp_tests` 9 项、`media_tests` 11 项、`process_lifecycle` 1 项（内部 5 项全通过）。新增代码零编译警告。
- `build/release`（`g++` Release）：**37/37 Passed**（1.03s）。
- `build/asan-ubsan`（`clang++` ASan + UBSan）：**37/37 Passed**（2.30s），无内存错误、泄漏或未定义行为。
- `build/tsan`（`clang++` TSan）：**37/37 Passed**（2.64s），多线程并发发布/订阅/退订/重推无数据竞争。
- `build/server`（`BUILD_TESTING=OFF` Release）：独立编译通过，`tests/process_test.py` **5/5 OK**（0.253s）。
- **未验证项**：无（M1.3 不含播放器出口，真实端到端画面验证按路线图归属 M1.4/M1.5）。
