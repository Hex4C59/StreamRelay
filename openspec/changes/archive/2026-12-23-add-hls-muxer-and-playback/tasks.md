# Tasks

**状态**　Ready for Acceptance（全部实现、单元测试、集成测试与 WSL2 四套预设实跑验证均已通过，待开发者验收）。

每项行为严格按红灯（失败测试与原因确认）→ 最小实现 → 重构回归推进，记录测试名、失败原因、命令与通过证据。开发者验收、归档和 Git 提交不列为自动完成任务。

## 1. H.264 Annex B 与 AAC ADTS 码流转换

- [x] 1.1 AC-01 / AC-02 实现 `src/protocol/hls/bitstream.hpp/.cpp`，编写测试验证 AVCC 转 Annex B（IDR 前补齐 SPS/PPS、原只读负载不变、非法长度拒绝）与裸 AAC 封装 7 字节 ADTS 头。
  - 验证用例：`HlsTest.AC01_AvccToAnnexBWithSpsPpsAndSourceImmutable`、`HlsTest.AC02_AacAdtsHeaderEncoding`（`debug` / `release` / `asan-ubsan` / `tsan` 均通过）。

## 2. 手写 188 字节 MPEG-TS 复用器

- [x] 2.1 AC-03 / AC-04 实现 `src/protocol/hls/ts_muxer.hpp/.cpp`（PAT/PMT + MPEG-2 CRC32、90 kHz PES PTS/DTS、42-bit PCR、PID 连续计数器与 188 字节填充），编写独立 TS 解析器逐包校验测试。
  - 验证用例：`HlsTest.AC03_AC04_TsMuxerPatPmtCrc32PesPcrAndContinuity`（独立解析器逐 188B 包校验 PAT/PMT CRC32、PID `0x0100`/`0x0101`、90 kHz PTS/DTS、IDR PCR 与 `random_access_indicator`、CC 连续性）。

## 3. 内存切片管理器与滑动 M3U8

- [x] 3.1 AC-05 / AC-06 / AC-07 / AC-08 实现 `src/protocol/hls/hls_manager.hpp/.cpp`，编写测试验证 IDR 边界切分、先发 TS 再原子替换 M3U8、滑动窗口与宽限期在途只读引用保护、超限废弃与 `#EXT-X-DISCONTINUITY` 及跨流代次重新发布。
  - 验证用例：`HlsTest.AC05_AC06_IdrSegmentationSlidingWindowAndGraceRetention`、`HlsTest.AC07_AC08_OversizeDiscardAndRepublishDiscontinuity`。

## 4. 统一 HTTP 路由、零拷贝分片发送与全量回归

- [x] 4.1 AC-09 扩展 HTTP 播放会话路由与 `src/main.cpp`，在同一 `--http-port` 上同时支持 `.flv`、`.m3u8` 与 `.ts`（通过 `SendUnit` 零拷贝发送只读分片），编写路由与错误处理单元测试。
  - 验证用例：`HlsTest.AC09_UnifiedHttpRoutingPlaylistSegmentAndErrors`（覆盖 `.m3u8` / `/index.m3u8` / `.ts` / `.flv` / `OPTIONS` / 非法方法 / 404）。
- [x] 4.2 AC-10 在 `tests/process_test.py` 新增同流并行播放 HTTP-FLV 与 HLS 并跨越一次重新发布的黑盒进程测试。
  - 验证用例：`test_m22_dual_flv_hls_and_republish`（`process_lifecycle` 及 `build/server` 独立回归 8/8 通过）。
- [x] 4.3 AC-11 / AC-12 在 WSL2 Linux 下通过 `debug`、`release`、`asan-ubsan`、`tsan` 四套 CMake 预设全量 CTest 及 `build/server` 独立构建，更新 `README.md` 并通过 `openspec validate add-hls-muxer-and-playback --strict`。
  - 实跑证据：
    - `debug` (g++): **60/60 PASSED** (4.89s)，零新增告警。
    - `release` (g++): **60/60 PASSED** (4.84s)，零新增告警。
    - `asan-ubsan` (clang++): **60/60 PASSED** (7.57s)，零 ASan/UBSan 报错。
    - `tsan` (clang++): 首轮 59/60（全部新增 HLS 用例通过，仅历史压力测试 `MediaStreamHub.AC12ConcurrentPublishSubscribeUnsubscribeStress` 因循环内栈变量 `last_media_seq` 按引用捕获触发 TSan 竞争）；修复 `tests/media_test.cpp` 为 `std::shared_ptr<std::atomic<std::uint64_t>>` 按值捕获后复跑 **60/60 PASSED** (7.62s)。
    - `build/server` (`-DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release`) + `python3 tests/process_test.py ./build/server/streamrelay -v`: **8/8 PASSED** (3.617s)。
    - 文档同步：已更新 `README.md` 并通过 `openspec validate add-hls-muxer-and-playback --strict`。
