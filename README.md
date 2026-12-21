# StreamRelay · 高性能多协议流媒体分发与边缘回源服务器

面向 Linux 的 C++17 直播服务器，参考 SRS 和 ZLMediaKit 的核心链路。目标是一次接入 H.264/AAC 直播流，向多路 HTTP-FLV 和 HLS 观众分发，并让边缘节点按需从源站拉流。协议解析与封装全部手写，禁止调用 FFmpeg 命令行或使用外部流媒体库代替实现。

**M1.1 本机网络验证已于 2026-12-21 验收并归档**　Linux 主程序当前仅提供显式 TCP 回显，尚无 RTMP、HTTP-FLV 或其他推拉流能力。

[基线记录](docs/baseline.md) · [开发制度](docs/development.md) · [恢复 OpenSpec](docs/development.md#恢复本地工具) · [路线图](ROADMAP.md) · [进程生命周期规格](openspec/specs/server-lifecycle/spec.md) · [TCP 连接规格](openspec/specs/tcp-connections/spec.md) · [M1.1 验收记录](openspec/changes/archive/2026-12-21-add-network-lifecycle/tasks.md#验证记录)

StreamRelay 独立构建和运行。下游应用边界见[架构设计](ARCHITECTURE.md#与业务应用的边界)。

## 在 Linux 下编译和运行

在项目根目录执行。WSL 可先执行 `cd /mnt/d/Projects/Applications/StreamRelay`。开发预设需要 CMake 3.21+、GNU Make、GCC 和 Python 3.8+。首次按下方说明准备 GoogleTest。

```sh
bash tools/prepare_googletest.sh
cmake --preset debug
cmake --build --preset debug --parallel 4
ctest --preset debug
./build/debug/streamrelay --echo --port 0
```

等待唯一一行 `READY tcp://127.0.0.1:<实际端口>`。在另一终端连接该端口，收到的字节与发送内容相同。按 Ctrl+C 或向该进程发 SIGTERM 停止，退出码为 0。再指定刚才的端口即可重启。启动失败时检查标准错误，无需手动清理端口。

将 `debug` 换成 `release`、`asan-ubsan` 或 `tsan` 可独立复测。后两套需要 Clang 及对应运行库。只构建服务时可使用 CMake 3.16+，无需测试工具。

```sh
cmake -S . -B build/server -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build/server --parallel 4
./build/server/streamrelay --echo --workers 1 --port 0
```

## 回显参数

必须显式指定 `--echo`，只接受以下可选的十进制整数参数。缺值、重复、越界、未知选项或带符号的值均以 `START_FAILED` 非零退出。

| 参数 | 范围 | 默认值 |
| --- | --- | --- |
| `--port` | 0 至 65535，0 自动分配 | 0 |
| `--workers` | 1 至 32 | 2 |
| `--idle-timeout-ms` | 1 至 3600000 | 30000 |
| `--write-timeout-ms` | 1 至 3600000 | 5000 |

空闲从接入或最近一次实际收发计算，写阻塞从待发数据停止推进时计算。新输入不能延长写阻塞期限。超时时仅关闭对应连接，分别报告 `idle_timeout` 或 `write_timeout`。

### 正常停机

收到 SIGINT 或 SIGTERM 后停止接入和读取，只发送已经进入待发队列的内容。标准错误显示 `DRAINING`。所有工作线程共用首次停机起算的 2 秒期限，队列空即提前关闭。到期仍无法发送时报告 `drain_timeout`，放弃余量并正常退出。重复信号不会延长等待。写给内核不保证对端应用已读。

接入上限为 256 条，含待交接连接。每个工作线程普通任务最多 64 项，关闭和停机独立处理。输入按 64 KiB 分段，单连接待发数据不超过 256 KiB。标准错误接管道时通过 Linux `/proc/self/fd/2` 独立开启非阻塞写入，管道满时可能丢失诊断行，以免拖住服务与停机。

### 慢读隔离

运行 `python3 tests/process_test.py ./build/debug/streamrelay Process.test_ac12`。测试固定一个工作线程，慢客户端缩小接收窗口并暂停读取，观察 `write_blocked` 后让另一个客户端核对 4 KiB 数据。继续填充慢连接，超过 256 KiB 输出上限时只关闭该连接，观察 `output_limit`，再次核对健康客户端和新接入。每轮限时 2 秒。

## 准备单元测试环境

在 Linux 运行 `bash tools/prepare_googletest.sh`。脚本首次通过 curl 下载 GoogleTest 1.17.0 源码，用 SHA-256 核对后本地编译，安装到 `.cache/googletest-1.17.0/`。再次运行复用已校验的压缩包。无需安装到系统目录。该步骤需要 Bash、curl、tar、sha256sum、CMake 和 C++17 工具链。

预设通过 `GTest_ROOT` 提供安装位置。网络单元测试在 `BUILD_TESTING` 分支内用 `find_package(GTest 1.17.0 EXACT CONFIG REQUIRED)` 查找，测试目标链接 `GTest::gtest_main` 并由 `gtest_discover_tests` 注册。CTest 注册 16 个 GoogleTest 用例和一个 Python 进程测试套件。后者可通过 `python3 tests/process_test.py ./build/debug/streamrelay -v` 单独执行。检测预设同时覆盖服务入口、网络库和测试目标。进程测试在 Linux 下会临时限制测试子进程的文件描述符数量，用于复现工作线程初始化失败。

## 可选的 LiveMesh 观察

StreamRelay 独立测试不依赖 LiveMesh。两项观察都只使用本机临时数据，各项目独立构建，互不导入对方的代码或二进制。

**OPT-01 样本比对**　在 LiveMesh 侧用 `signaling_interop` 的 `write join-0007 1001` 在新临时目录生成合成 `request.bin`。只把无凭据样本交给 Linux 测试端。按上文启动回显，在第二个终端运行 `python3 tools/check_echo.py <实际端口> <样本路径> 21`。最后一个参数是从零开始的切分位置，本次 26 字节样本在第一个中文字符内部切分。样本变化后需重新确定偏移。核对逐字节、指定切分和双份合并三轮返回值，测试结束后停止回显。此处只比对字节，不解码成进房应答。

**OPT-02 跨进程观察**　按 LiveMesh 的本机会话演示准备已初始化的独立测试库，在 Windows 启动 Go 后台，客户端指定该后台的 WebSocket 端点与 `--heartbeats 6`。保持标准输入打开，避免被客户端视为退出。两个项目各自使用自己的回环端口。

1. 在 Linux 执行 `./build/debug/streamrelay --echo --workers 1 --idle-timeout-ms 60000 --write-timeout-ms 60000`，使用同一个观察端按单调时间记录两套进程的行输出。
2. 第一次 PONG 后按慢读用例将接收窗口设为 4096 字节，发送 150000 字节后停止读取。在 `write_blocked` 后通过另一连接核对 4096 字节回显，保持慢连接不读。
3. 第二次 PONG 后，按前两次间隔预估下一次响应，提前约 1 秒向 StreamRelay 发 SIGTERM。核对 `DRAINING`、`drain_timeout` 和退出时间。
4. 确认原业务会话从 `ping-1` 到 `ping-6` 连续响应后正常退出，积压期间、排空期间、退出后各至少有一次响应。错过观察窗口就标明未覆盖并重测。可选结果与独立测试分别记录，不代表已对接媒体协议。

## 目录与能力

| 模块 | 当前职责或计划 |
| --- | --- |
| `src/main.cpp`、`src/net/server.cpp` | 参数、信号、监听、就绪和工作线程交接 |
| `src/net/worker.cpp`、`src/net/inbox.hpp` | 非阻塞读写、epoll ET、任务唤醒和限时停机 |
| `src/net/connection.hpp`、`buffer.hpp`、`deadlines.hpp` | 待发字节与偏移、容量、超时刷新 |
| `src/net/connections.hpp`、`slots.hpp` | 连接表、代次、接入额度和定时记录 |
| `src/protocol/rtmp/` | 计划实现 握手、Chunk、AMF0、推流会话和 H.264/AAC 解析 |
| `src/media/` | 计划实现 统一 MediaPacket、只读负载共享、GOP 缓存和慢消费者保护 |
| `src/protocol/flv/` | 计划实现 HTTP Chunked 和 FLV Tag 封装，热流首帧目标 500 ms 级 |
| `src/protocol/hls/` | 计划实现 MPEG-TS 封装、关键帧切片、内存播放列表 |
| `src/cluster/` | 计划实现 Origin / Edge 模式、同流回源合并、无人观看后释放连接 |
| `tests/`、`configs/`、`tools/` | 单元与进程测试、配置预留、测试依赖准备和样本比对 |

从 [架构设计](ARCHITECTURE.md) 查看数据流、线程归属和回源时序。开发前请阅读 [仓库规范](AGENTS.md)，按 [路线图](ROADMAP.md) 中的里程碑和验收条件推进。
