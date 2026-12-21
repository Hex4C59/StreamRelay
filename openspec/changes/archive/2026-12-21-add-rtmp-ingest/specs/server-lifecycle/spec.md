# server-lifecycle Specification

## REMOVED Requirements

### Requirement: 显式启动本机回显
**Reason**: 按 M1.1 约定，`--echo` 仅用于网络底座独立验证，在 M1.2 接入 RTMP 协议后从主程序移除，避免保留无用兼容入口。
**Migration**: 主程序统一改用 `--rtmp` 启动；M1.1 的底层网络传输与生命周期单元测试保留在 `network_tests` 中通过内部回显会话桩继续回归。

## ADDED Requirements

### Requirement: 显式启动本机 RTMP 推流服务

StreamRelay SHALL 仅在显式选择 `--rtmp` 且所有参数合法时启动 RTMP 推流服务，固定监听 IPv4 回环地址 `127.0.0.1`。支持十进制整数参数 `--port`（0 至 65535，默认 1935）、`--workers`（1 至 32，默认 2）、`--idle-timeout-ms`（默认 30000）与 `--write-timeout-ms`（默认 5000）。两个超时值均允许 1 至 3600000 毫秒。端口 0 表示由系统分配。

#### Scenario: AC-15 启动 RTMP 服务并报告真实就绪地址
- **GIVEN** 使用 `streamrelay --rtmp --port 0 --workers 2` 或 `streamrelay --rtmp`
- **WHEN** 监听成功且所有工作线程已可接收连接
- **THEN** 标准输出及时刷新且仅报告一次 `READY rtmp://127.0.0.1:<实际端口>`，其中 `--port 0` 分配非零端口，省略 `--port` 时为 `1935`
- **AND** 客户端读到该行即可建立 TCP 连接并开始 RTMP 握手，无需额外等待，也没有其他地址的监听

#### Scenario: AC-16 缺少 --rtmp 或传入旧 --echo 均报参数错误
- **WHEN** 缺少 `--rtmp`、传入已移除的 `--echo`、选项未知或重复、值缺失，或数值包含符号、非数字、越界或溢出
- **THEN** 进程不监听，不打印 `READY`，以非零状态退出
- **AND** 标准错误包含 `START_FAILED` 和出错选项或缺失模式的原因，不静默回退到旧回显模式或默认值
