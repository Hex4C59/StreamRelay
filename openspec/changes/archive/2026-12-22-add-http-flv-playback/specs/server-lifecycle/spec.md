# server-lifecycle Specification

## MODIFIED Requirements

### Requirement: 显式启动本机 RTMP 推流服务

StreamRelay SHALL 仅在显式选择 `--rtmp` 且所有参数合法时启动 RTMP 推流与 HTTP-FLV 播放服务，固定监听 IPv4 回环地址 `127.0.0.1`。支持十进制整数参数 `--port`（0 至 65535，默认 1935）、`--http-port`（0 至 65535，默认 8080）、`--workers`（1 至 32，默认 2）、`--idle-timeout-ms`（默认 30000）与 `--write-timeout-ms`（默认 5000）。两个超时值均允许 1 至 3600000 毫秒。端口 0 表示由系统分配。缺值、重复、越界、未知选项或启动任一监听端口失败 MUST 打印 `START_FAILED <原因>` 并以非零状态码退出，不得报就绪。

#### Scenario: AC-15 启动 RTMP 服务并报告真实就绪地址
- **GIVEN** 使用 `streamrelay --rtmp --port 0 --http-port 0 --workers 2` 或 `streamrelay --rtmp`
- **WHEN** 双监听成功且所有工作线程已可接收连接
- **THEN** 标准输出及时刷新且仅报告一次 `READY` 就绪行，依次包含 RTMP 实际回环地址与 HTTP-FLV 实际回环地址，其中 `--port 0` 与 `--http-port 0` 分配非零端口，省略时分别为 `1935` 与 `8080`
- **AND** 客户端读到该行即可建立 TCP 连接并开始 RTMP 握手或 HTTP-FLV 拉流，无需额外等待，也没有其他地址的监听

#### Scenario: AC-16 缺少 --rtmp 或传入旧 --echo 均报参数错误
- **WHEN** 缺少 `--rtmp`、传入已移除的 `--echo`、选项未知或重复、值缺失，或数值包含符号、非数字、越界或溢出
- **THEN** 进程不监听，不打印 `READY`，以非零状态退出
- **AND** 标准错误包含 `START_FAILED` 和出错选项或缺失模式的原因，不静默回退到旧回显模式或默认值

#### Scenario: AC-13 双端口启动就绪行与独立重启
- **GIVEN** 本机回环端口空闲
- **WHEN** 执行 `./build/server/streamrelay --rtmp --port 0 --http-port 0`
- **THEN** 标准输出及时刷新且打印唯一一行 `READY` 就绪行，依次包含 RTMP 实际回环地址与 HTTP-FLV 实际回环地址（分别对应 `--port` 与 `--http-port` 绑定的实际端口）
- **AND** 收到 `SIGINT` 或 `SIGTERM` 后在 2 秒期限内干净退出（退出码 0），两个端口均可立即再次绑定

#### Scenario: AC-14 任一端口占用或参数非法 Fail-Fast
- **GIVEN** `--http-port` 指定的端口已被占用，或传入非法/重复/越界的 `--http-port` 参数
- **WHEN** 启动服务
- **THEN** 进程打印 `START_FAILED <原因>` 并以非零状态退出，不打印 `READY` 行，不泄漏已打开的另一监听 fd
