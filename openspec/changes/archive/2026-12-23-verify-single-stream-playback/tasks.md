# Tasks

**状态**　Archived（2026-12-23 开发者确认带已知缺口放行验收：VLC `caching=300` 热流首帧 P95 = `1354.45 ms` 留作已知缺口记录，其余场景全部通过）。

每项服务端行为按红灯 → 最小实现 → 重构回归推进。真实互通结果按场景记录命令、版本、原始数据位置和判定。开发者验收、归档、Git 提交不列为自动完成任务。

## 1. Script Tag 缺陷修复

- [x] 1.1 AC-01 在 `tests/flv_test.cpp` 新增 `FlvMuxer.M15AC01ScriptTagStripsSetDataFrame` 字节样本测试，运行并确认因输出仍含 `@setDataFrame`（长度 0x35 而非 0x25）而失败。
- [x] 1.2 AC-02 新增 `FlvMuxer.M15AC02ScriptTagWithoutPrefixUnchanged` 覆盖无前缀、截断前缀与其他 13 字节名称三种负载，确认现状通过。
- [x] 1.3 AC-01 / AC-02 在 `src/protocol/flv/muxer.cpp` 实现 `script_prefix_length` 只读跳过，`flv_tests` 8/8 通过；在 `tests/process_test.py` 补齐真实 RTMP→HTTP-FLV 首 Script Tag 以 `onMetaData` 开头且不含 `@setDataFrame` 断言。
- [x] 1.4 WSL2 `debug`、`release`、`asan-ubsan`、`tsan` 四套预设全量 CTest（均 45/45）与 `build/server` 独立构建（6/6）回归通过。

## 2. 验收工具

- [x] 2.1 `tools/prepare_players.ps1` 固定 VLC `3.0.24`（SHA-256）与 flv.js `1.6.2`（SHA-512），下载解压到 `.cache/players/` 并校验哈希，重复运行保持幂等。
- [x] 2.2 `tools/m15_assets.py` 生成 `.cache/m15/tone_440.wav` 与 `tone_880.wav`（各 1,920,044 字节）。
- [x] 2.3 `tools/obs_control.mjs` 实现 obs-websocket v5 鉴权、专用配置 `StreamRelay-M15`（含 `streamEncoder.json` 固定 x264 CBR 2500 kbps / 2 s GOP）与场景 `M15-A`/`M15-B` 创建、场景切换、推流启停与状态查询。
- [x] 2.4 `tools/flvjs_probe.html` 与 `tools/m15_web_server.mjs` 实现首帧、连续（含 `--headless` 防桌面遮挡）、重连、重发布观察模式和颜色/音调判别，结果写入 JSONL。
- [x] 2.5 `tools/vlc_probe.py` 实现相同模式（libvlc 3.0.24 ctypes、8 槽位 vmem 缓冲池、初启缓冲与再缓冲区分及 S16N 音频回调）。
- [x] 2.6 `tools/m15_report.py` 实现最近秩 P50/P95/最大值、失败按 `+inf` 计入、连续播放与颜色/音调汇总，`--self-test` 通过。
- [x] 2.7 用 FFmpeg 红/440 Hz 与蓝/880 Hz 测试源联调 `vlc_probe.py` 与 `flvjs_probe.html`（不计入验收），确认能准确区分 A/B。

## 3. 真实互通验收（OBS 33.0.3 + VLC 3.0.24 / flv.js 1.6.2，不启动 LiveMesh）

- [x] 3.1 AC-03 热流中途加入：VLC 与 flv.js 均 PASS（见验证记录与报告）。
- [x] 3.2 AC-04 连续播放 10 分钟：VLC 17,998/18,000（PASS）；flv.js 首次桌面窗口受遮挡干扰（6,722 帧但音频 600 s 无断），复测 Chrome `--headless=new` 无遮挡 17,999/18,000（PASS）。
- [x] 3.3 AC-05 主动重连 10 次：VLC 10/10、flv.js 10/10 均 PASS，结束后 8080 端口残留连接 0。
- [x] 3.4 AC-06 断流后切换场景 B 重新发布：两播放器均检测到流结束，停流期间 HTTP `404`，重推后代次严格递增，11 s 采样内 100% 为 B 与 880 Hz、零 A/440 Hz，PASS。
- [x] 3.5 AC-07 热流首帧 30 次：flv.js (`stash=off`) P50 `12.10 ms` / P95 `61.70 ms`（**PASS**）；VLC (`caching=300`) P50 `74.95 ms` / P95 `1354.45 ms`（**FAIL**，双峰分布，已记录根因，按确认约定本次不调优）；VLC (`caching=1000` 参考) P50 `68.55 ms` / P95 `1417.16 ms`。
- [x] 3.6 AC-08 冷启动各 5 次：flv.js `741.7–850.6 ms`（5/5 出帧），VLC `2268.5–2299.9 ms`（5/5 出帧），已单列记录。

## 4. 文档与自审

- [x] 4.1 新增 `docs/m1.5-acceptance.md`，记录环境、版本、参数、测量口径、完整结果、VLC 双峰根因与未验证项。
- [x] 4.2 更新 `README.md` 实测版本、Script Tag 说明与断流实际行为，更新 `AGENTS.md` 进度说明。
- [x] 4.3 `openspec validate verify-single-stream-playback --strict` 与工作区自审完成。

## 验证记录

- **确认范围与日期**：2026-12-22 开发者确认同机回环、VLC/flv.js 便携缓存下载、OBS websocket 启用、VLC `network-caching=300` 主判定与首帧超标仅记录不调优。
- **TDD 红灯与回归**：
  - 红灯：`./build/debug/flv_tests --gtest_filter='FlvMuxer.M15*'` 中 `M15AC01ScriptTagStripsSetDataFrame` 失败，实际输出仍带 `\x02\x00\x0d@setDataFrame`（Tag DataSize `0x35` vs 预期 `0x25`）。
  - 绿灯与四套预设全量回归：`debug` 45/45（`3.01 s`）、`release` 45/45（`2.91 s`）、`asan-ubsan` 45/45（`4.91 s`）、`tsan` 45/45（`4.94 s`）、`build/server` `process_test.py` 6/6（`2.024 s`）。
- **工具离线自检**：`node --check`、`py_compile`、`python tools/m15_report.py --self-test`、`python tools/m15_assets.py`、`pwsh -NoProfile -File tools/prepare_players.ps1`、libvlc 加载（`3.0.24 Vetinari`）全部通过。
- **实机原始产物**：`test-results/m15/20261222-run1/`（含 `server.log`、`tcp_rtt.json`、`ac03_*` 至 `ac08_*` JSONL 及 `ss -tniH` 字节统计）。
- **通过与未达标项**：AC-01、AC-02、AC-03、AC-04（VLC + flv.js 无遮挡复测）、AC-05、AC-06、AC-07（flv.js）均通过；**AC-07（VLC `caching=300`）P95 = `1354.45 ms` > `500 ms` 未达标**（25/30 次为 `59–93 ms`，5/30 次落在 GOP 边界极短缓存窗口跳至 `1334–1403 ms`）；AC-08 单列记录。
- **未验证项**：跨物理机局域网、VLC OS 合成延迟、LiveMesh 联合验收。
- **环境收尾**：测试结束后已停止 WSL `streamrelay` 与 Windows OBS，清理 OBS `.sentinel`，并恢复 OBS `obs-websocket/config.json` 原始关闭状态（保留专用配置 `StreamRelay-M15` 以便复测）。
