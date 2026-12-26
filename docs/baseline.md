# StreamRelay M0 工程基线

**2026-12-21 · Accepted，开发者已验收。** 本次验收覆盖 M0-01 至 M0-07，包括独立仓库、开发制度、规格工具和 Linux 测试环境。保留 `src/main.cpp` 的最小入口。M1.1 的网络与进程生命周期另行提案和验收。

## 环境与复现

| 用途 | 实测环境 |
| --- | --- |
| 工作区与版本管理 | Windows，Git 2.49.0.windows.1，本地 `main` |
| 规格工具 | Node.js 24.22.1、npm 11.19.1、OpenSpec 2.4.1，项目级 Codex 核心技能 7 个 |
| 执行环境 | WSL2 Ubuntu 24.04.4 LTS，x86_64，Linux 6.18.33.2 |
| 常规构建 | C++17、GCC 13.3.0、GNU Make 4.3、CMake / CTest 3.28.3 |
| 内存、未定义行为与竞争检查 | Clang 18.1.3，ASan 和 UBSan 同组，TSan 单独构建 |
| 单元测试环境 | GoogleTest 1.17.0，项目本地静态库，未链接到服务进程 |

以下为 M0 当时的历史命令（最小入口会自行退出），不要直接用于现行服务。现在请按[当前构建和测试步骤](../README.md#在-linux-下编译和运行)设置 `CACHE_ROOT`、准备 GoogleTest 和运行四个预设；服务进程生命周期由 CTest 验证。

```bash
set -e
for preset in debug release asan-ubsan tsan; do
    cmake --preset "$preset"
    cmake --build --preset "$preset" --parallel 2
    "./build-$preset/streamrelay"
    ctest --preset "$preset"
done
```

## 验证记录

| 编号 | 检查 | 实测结果 |
| --- | --- | --- |
| M0-01 | Git 隔离与换行 | `git init -b main` 建立独立仓库。检查 `git check-ignore -v`、`git check-attr` 和待入库文件。文本统一 LF，媒体和二进制样本禁用文本转换。构建目录、测试结果、依赖缓存、CLI 和生成技能不会入库 |
| M0-02 | 工具恢复 | 按[恢复本地工具](development.md#恢复本地工具)在临时副本运行 `npm ci` 和项目级初始化，生成 7 个技能。核对版本、根路径、项目配置和协作规范。原配置内容不变 |
| M0-03 | OpenSpec 工作流 | 本项目 `doctor` 健康，活动变更和现行规格均为 0。临时副本中核对四类文档规则和实施、归档指引。测试增量缺少场景时严格校验失败，加入场景后 1/1 通过。样例未进入本项目 |
| M0-04 | 启动与回归 | 改动前 Release 的 `startup_smoke` 为 1/1。改动后四套预设分别为 1/1，均输出 `StreamRelay skeleton` 并正常退出。关闭 `BUILD_TESTING` 后仍可独立构建和启动 |
| M0-05 | 测试发现和失败传播 | 在独立临时工程通过 `find_package`、`GTest::gtest_main` 和 `gtest_discover_tests` 注册一个用例。传入错误值，CTest 报 1 项失败。改回预期值，1/1 通过。使用不匹配的过滤表达式时预设返回失败 |
| M0-06 | 检查工具隔离 | 核对编译与链接参数，常规构建无检测参数，内存组为 `-fsanitize=address,undefined`，并发组为 `-fsanitize=thread`。传入未知的 `STREAMRELAY_SANITIZER` 时配置失败 |
| M0-07 | 干净工作区 | 用临时 Git 仓库检出 30 个拟入库文件，逐一比对内容。没有本地依赖或构建缓存时，按 README 直接构建 Release 和使用 Debug 预设，启动检查各 1/1。测试准备脚本拒绝校验值不符的压缩包，使用正确缓存后离线编译成功 |

**本机限制**　GCC 13 的 TSan 在此 WSL 环境运行最小入口时出现过进程崩溃和 `unexpected memory mapping`。改用 Clang 18 后，最小入口连续运行三次成功，TSan 预设也通过。未修改系统地址随机化设置。其他主机需按实际工具链复验。

**覆盖范围**　项目只有一项启动测试。GoogleTest 的正反例只验证测试工具链。当前没有网络、线程调度或音视频业务用例，未测推拉流、性能、OBS、VLC、flv.js 或 LiveMesh 联调。后续按[路线图](../ROADMAP.md)分开验收。

## 仓库边界

版本库保存源码、CMake 配置与预设、文档、示例、测试准备脚本、OpenSpec 规格库和 npm 清单与锁文件。保持 `.agents/node_modules/`、`.agents/skills/`、`.cache/`、构建目录和 `test-results/` 仅在本机。真实凭据禁止写入版本库。基线初始化不包含 Git 提交、远端配置或推送。
