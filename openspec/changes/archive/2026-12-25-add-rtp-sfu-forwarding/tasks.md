# Tasks: 最小 RTP/SFU 转发（StreamRelay）

- [x] T1 写失败测试：`tests/rtc_test.cpp` 覆盖 RTP 解析边界、HELLO 鉴权、用途隔离、同键扇出、撤销/到期断流与状态查询；`tests/rtc_process_test.py` 覆盖真实 UDP 进程。
- [x] T2 扩展 `src/access/control.hpp/.cpp`：`Purpose::kRtcPublish` / `kRtcListen`、`RtcStateQuery` 与 `/control/v1/rtc/sessions`。
- [x] T3 新增 `src/rtc/` 与 `AGENTS.md`，实现 `RtpPacket`、`RtcServer`（无独立 `RtcHub` 文件，扇出与会话表由 `RtcServer` 统一持有）。
- [x] T4 接入 `src/net/server.hpp/.cpp`、`src/main.cpp`、`CMakeLists.txt` 与 `tools/rtc_peer.py`。
- [x] T5 Linux 四套预设构建与 CTest 全量通过。
- [x] T6 同步 `README.md`、`ARCHITECTURE.md`、`ROADMAP.md` 与各级 `AGENTS.md`。

## 验证记录（Verified → Accepted 2026-12-25）

- **环境**：WSL2 Ubuntu 24.04.4、GCC 13.3.0 / Clang 18.1.3、CMake 3.28.3、Python 3.12.3、GoogleTest 1.17.0。
- **四套预设**：分别执行 `cmake --preset <debug|release|asan-ubsan|tsan>`、`cmake --build --preset <preset> -j4`、`ctest --preset <preset> --output-on-failure`，每套 **99/99** 通过（含 `rtc_tests` 的 5 项与 `rtc_process_lifecycle` 的 2 项）。ASan/UBSan 与 TSan 未见 Sanitizer 诊断。
- **覆盖**：`AC-RTC-01`–`AC-RTC-06` 由单元测试与真实 UDP 进程测试覆盖；票据与控制令牌未出现在进程输出或日志。
- **双项目联调**：与 LiveMesh `add-streamrelay-rtc-mic` 联合验证真实麦位授权、RTP 逐包转发、下麦/关播撤权与旧凭据 `HELLO_DENIED`；详见对端归档 `tasks.md`。
- **未验证项**：ICE/DTLS/SRTP/SDP、WebRTC 网关、混流、转码、RTC 长时容量与多实例部署；StreamRelay 重启后票据不持久化。
