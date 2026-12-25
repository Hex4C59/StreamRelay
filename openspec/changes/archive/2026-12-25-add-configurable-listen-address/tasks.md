# Tasks

**状态**　Accepted（开发者于 2026-12-25 确认提案范围、编号场景、关键设计与验证计划，并于 2026-12-25 验收并授权同步正式规格与归档；归档位置 `openspec/changes/archive/2026-12-25-add-configurable-listen-address/`。验收不授予 Git 提交、推送或部署权限，本地改动仍保留未提交）。

每项行为按红灯（失败测试与原因确认）→ 最小实现 → 重构回归推进。环境：WSL2 `Ubuntu-24.04`，GCC 13.3 / Clang 18.1，非回环网卡 IPv4 `172.20.106.76`（`eth0`）。

## 1. 流键 IP/localhost 归一与 Host 头校验

- [x] 1.1 AC-10（rtmp-ingest 增量）在 `tests/rtmp_test.cpp`、`tests/flv_test.cpp` 先写失败测试：`RtmpStreamKey.AC10IpLiteralAndLocalhostMapToDefaultVhost` 与 `FlvHttpParser.AC03AC04SegmentedParsingStreamKeyAndErrorRejection`（扩展断言）。
  - **红灯记录**（命令：`cmake --build --preset debug --target rtmp_tests flv_tests --parallel 4 && ctest --preset debug -R "RtmpStreamKey|FlvHttp" --output-on-failure`）：
    - `RtmpStreamKey.AC10IpLiteralAndLocalhostMapToDefaultVhost` 失败：`192.168.1.20`、`10.0.0.5`、`LOCALHOST`、`[2001:db8::1]` 的 vhost 不等于 `__defaultVhost__`（原实现把非 `127.0.0.1` 一律当域名 vhost，或 `authority.rfind(':')` 把 IPv6 截坏）。
    - `FlvHttpParser.AC03AC04SegmentedParsingStreamKeyAndErrorRejection` 失败：重复 `Host`、含空格/非法端口/`@`/`/` 的 `Host` 均被原解析器接受，`normalize_http_stream_key("host:abc", ...)` 返回 true。失败原因与 AC-10 完全对应。
- [x] 1.2 最小实现 `src/protocol/rtmp/stream_key.hpp/.cpp`：新增自包含 `parse_authority`（处理 `[IPv6]`、端口合法性 0–65535、拒绝控制/分隔字符与裸多冒号），`normalize_stream_key` 对 `inet_pton(AF_INET/AF_INET6)` 命中的 IP 字面量及 `localhost` 统一返回 `kDefaultVhost`（`__defaultVhost__`），域名仍小写保留独立 `vhost`；`src/protocol/flv/http_session.cpp` 的 `HttpRequestParser` 拒绝重复 `Host` 和未通过 `parse_authority` 校验的 `Host`，`normalize_http_stream_key` 同步校验。
  - **绿灯与回归**：`ctest --preset debug -E "process_lifecycle|loadtest_smoke"` → **83/83 通过**。

## 2. `--listen` 参数、绑定与 `READY` 输出

- [x] 2.1 AC-15、AC-16、AC-17、AC-18、AC-19 编写黑盒进程测试 `tests/listen_address_test.py`（5 个用例），注册 CTest `listen_address_lifecycle`。
  - **红灯记录**（`ctest --preset debug -R listen_address_lifecycle --output-on-failure`）：进程报 `START_FAILED unknown option --listen` 非零退出，5 个用例中 3 个报 `unexpected startup line b''` 失败，其余参数检查断言失败（原实现不认识 `--listen`）。
- [x] 2.2 最小实现：`Options` 增加 `listen_address = "127.0.0.1"`；`src/main.cpp` 解析并校验 `--listen`（`inet_pton(AF_INET)` + `inet_ntop` 规范化比较，拒绝 `127.1` 等非规范形式与 `localhost`/`::1`）；`src/net/server.cpp` 的 `bind_listener_address` 按 `options.listen_address` 绑定，`READY` 打印实际绑定地址与 `getsockname` 端口，绑定失败错误含 `rtmp`/`http`、`listen <ip>:<port>`、`bind` 原因（保留原 `process_test.py` 的 `bind` 断言兼容）。`ControlServer` 未改动，仍硬编码 `INADDR_LOOPBACK`。
  - **绿灯证据**：`ctest --preset debug -R "listen_address_lifecycle|process_lifecycle|access_process_lifecycle" --output-on-failure` → **3/3 通过**。覆盖：默认回环隔离、绑 `172.20.106.76` 时 `127.0.0.1` 媒体连接拒绝（`ECONNREFUSED`）而 `172.20.106.76` 可带票据推流与播放、控制口在 `172.20.106.76` 上拒连、绑 `0.0.0.0` 时 `tcUrl=rtmp://172.20.106.76:...` 推流与 `Host: 127.0.0.1` 拉流以及跨网卡地址拉流命中同一 `__defaultVhost__` 流、Edge 绑 `0.0.0.0` 向 `172.20.106.76` 回源成功、不可绑定地址 `192.0.2.123` 与端口占用 Fail-Fast 且端口立即释放。
- [x] 2.3 扩展 `parse_origin_endpoint` 支持 `[ipv6]:port` 与 `http_flv_upstream.cpp` 的 `resolve_address`（`AF_INET`/`AF_INET6`/`getaddrinfo(AF_UNSPEC)`）。
  - **红灯**：`EdgeRelayTest.AC09_OriginEndpointParser` 新增 `[::1]:1935` 断言失败（原实现拒绝 host 含 `:`）。
  - **绿灯与全量**：`ctest --preset debug --output-on-failure` → **87/87 通过**（25.73 s）。

## 3. 全量回归、文档与交付

- [x] 3.1 在 WSL2 运行四套预设与 `build/server` 独立构建验证（日志在 `test-results/m3-post-20261225/c1-*.log`）：
  - `debug`：**87/87 通过**。
  - `asan-ubsan`（clang++）：**87/87 通过**（30.82 s），零 ASan/UBSan 报错。
  - `tsan`（clang++）：**87/87 通过**（30.21 s），零 TSan 报错。
  - `build/server`（`-DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release`）独立进程测试：`process_test.py` **9/9 OK**、`access_process_test.py` **7/7 OK**、`listen_address_test.py` **5/5 OK**。
  - 各构建日志 `grep -i "warning:"` 无输出（零新增编译告警）。
  - **`release` 已知既有偶发说明**：首次全套运行 86/87，失败项为与本变更代码无关的既有测试 `AccessEndpointTest.AC07HeaderAndBodySizeBoundaries`（`access_control_test.cpp:247`，9216 字节超限头预期收到 `400`，实际 `response` 为空）。单独重跑立即通过；连续独立进程重复 40 次复现 **1 次失败**。根因：`ControlServer`（本变更未改动）发现头超限即发 400 并 `close(fd)`，此时请求还有未读字节留在接收缓冲区，内核因此发送 `RST` 而非 `FIN`，客户端来不及读走 400 即被 RST 清空接收缓冲。这是既有 `ControlServer` 连接关闭行为的竞态，不在本变更已确认范围内，未做越界修改，留待开发者决定是否单独立项修复（本变更自身改动的模块在该次 release 运行中全部通过）。
- [x] 3.2 更新 `README.md`（`--listen` 参数、vhost IP/localhost 归一规则、跨机 LiveMesh `--publish-base`/`--play-base` 示例与边界说明）、`ARCHITECTURE.md` 与 `ROADMAP.md`。
- [x] 3.3 `openspec validate add-configurable-listen-address --strict` 通过（输出 `Change 'add-configurable-listen-address' is valid`）。

## 未验证项

- 跨物理机真实网络推拉流与多网卡复杂路由（仅在本机 WSL 非回环网卡地址 `172.20.106.76` 与 `0.0.0.0` 验证）。
- 域名 `vhost` 与回源 `Host` 不一致时的跨域名回源（属配置约束，文档已说明推流/拉流需对齐域名或使用 IP/`localhost`）。
- 鉴权 Origin–Edge 回源（属变更二 `add-authenticated-origin-relay` 范围）。
- Git 提交、推送、部署、正式规格同步与归档（均未执行，待开发者明确验收与授权）。

## 开发者验收（2026-12-25）

- **验收结论**：Accepted。开发者确认验收 `add-configurable-listen-address`，包括 `--listen <ipv4>` 监听地址与 `READY` 输出、IP/localhost 归一 `__defaultVhost__` 与域名独立 vhost、重复/畸形 `Host` 头拒绝、`--origin [IPv6]:port` 解析，以及四套 Linux 预设 94/94 与独立 Release 进程测试（`process_test.py` 9/9、`access_process_test.py` 7/7、`listen_address_test.py` 5/5、`auth_relay_process_test.py` 4/4）。
- **验收范围边界**：未包含跨物理机实测与多网卡复杂路由；既有 `ControlServer` 超限头关闭触发 RST 偶发问题未修改（已记录根因）。
- **归档**：经开发者授权，同步 `server-lifecycle`、`rtmp-ingest` 正式规格并将变更移入 `openspec/changes/archive/2026-12-25-add-configurable-listen-address/`；本次验收不授予 Git 提交、推送或部署权限。
