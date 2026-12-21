# StreamRelay · 高性能多协议流媒体分发与边缘回源服务器

面向 Linux 的 C++17 直播服务器，参考 SRS 和 ZLMediaKit 的核心链路。目标是一次接入 H.264/AAC 直播流，向多路 HTTP-FLV 和 HLS 观众分发，并让边缘节点按需从源站拉流。协议解析与封装全部手写，禁止调用 FFmpeg 命令行或使用外部流媒体库代替实现。

**M0 工程基线已验收**　可执行文件只打印一行文字并以 0 退出。当前没有端口监听、配置加载或推拉流功能。以下性能指标均为后续验收目标。

[工程基线与验证记录](docs/baseline.md) · [Spec + TDD 开发制度](docs/development.md) · [恢复 OpenSpec](docs/development.md#恢复本地工具) · [开发路线图](ROADMAP.md)

StreamRelay 独立构建和运行。LiveMesh 等下游应用可按[公开媒体接口边界](ARCHITECTURE.md#与业务应用的边界)接入，无需共享源码、数据库或部署环境。

## 在 Linux 下编译和运行

在 Linux 项目根目录执行。使用本机 WSL 时可先执行 `cd /mnt/d/Projects/Applications/StreamRelay`。常规开发使用 CMake 3.21 或更高版本、GNU Make 和支持 C++17 的 GCC。以下命令不依赖 Node.js、GoogleTest 或 LiveMesh。

```sh
cmake --preset debug
cmake --build --preset debug --parallel 2
./build-debug/streamrelay
ctest --preset debug
```

预期输出为 `StreamRelay skeleton`。CTest 的 `startup_smoke` 只检查最小入口能在 5 秒内正常退出。将命令中的 `debug` 换成 `release`、`asan-ubsan` 或 `tsan` 可独立复测。后两套需要 Clang 及对应的运行库。各预设使用独立的 `build-<名称>/`，没有匹配测试时 CTest 返回失败。

如使用 CMake 3.16 至 3.20，或只想直接构建 Release，可使用以下命令。

```sh
cmake -S . -B build -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release
make -C build -j"$(nproc)"
./build/streamrelay
(cd build && ctest --output-on-failure)
```

## 准备单元测试环境

在 Linux 运行 `bash tools/prepare_googletest.sh`。脚本首次通过 curl 下载 GoogleTest 1.17.0 源码，用 SHA-256 核对后本地编译，安装到 `.cache/googletest-1.17.0/`。再次运行复用已校验的压缩包。无需安装到系统目录。该步骤需要 Bash、curl、tar、sha256sum、CMake 和 C++17 工具链。

预设通过 `GTest_ROOT` 提供安装位置。后续单元测试在 `BUILD_TESTING` 分支内用 `find_package(GTest 1.17.0 EXACT CONFIG REQUIRED)` 查找，测试目标链接 `GTest::gtest_main` 并由 `gtest_discover_tests` 注册。当前还没有业务单元测试。启动检查、工具链自检和真实推拉流分开计数。

## 计划能力与目录

| 模块 | 计划职责 |
| --- | --- |
| `src/net/` | 主从 Reactor、非阻塞 socket、epoll ET、自定义 Buffer、连接超时 |
| `src/protocol/rtmp/` | 握手、Chunk、AMF0、推流会话和 H.264/AAC 解析 |
| `src/media/` | 统一 MediaPacket、只读负载共享、GOP 缓存和慢消费者保护 |
| `src/protocol/flv/` | HTTP Chunked 和 FLV Tag 封装，热流首帧目标 500 ms 级 |
| `src/protocol/hls/` | MPEG-TS 封装、关键帧切片、内存播放列表 |
| `src/cluster/` | Origin / Edge 模式、同流回源合并、无人观看后释放连接 |
| `tests/`、`configs/`、`tools/` | 测试、配置样例、测试依赖准备与后续压测工具 |

从 [架构设计](ARCHITECTURE.md) 查看数据流、线程归属和回源时序。开发前请阅读 [仓库规范](AGENTS.md)，按 [路线图](ROADMAP.md) 中的里程碑和验收条件推进。
