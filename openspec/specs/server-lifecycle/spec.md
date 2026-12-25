# server-lifecycle Specification

## Purpose

让操作者和进程测试能够判断 StreamRelay 何时可以接收本机连接、为何启动失败，以及停机时哪些数据仍会发送。进程退出后应能立即启动下一次独立验证。

## Requirements

### Requirement: 启动失败对外可见并释放资源

进程 SHALL 在初始化全部成功前禁止发布就绪。启动失败时须报告失败环节、撤销已创建的资源并以非零状态退出。

#### Scenario: AC-03 指定端口已被占用
- **GIVEN** 另一个进程正在回环地址监听指定的非零端口
- **WHEN** StreamRelay 尝试监听同一地址和端口
- **THEN** 标准错误包含 `START_FAILED` 和绑定失败原因，无 `READY`，进程非零退出
- **AND** 不自动改用其他端口，原监听者仍然可用

#### Scenario: AC-04 部分工作线程初始化失败
- **GIVEN** 启动过程中已有资源分配成功，测试使后续工作线程初始化失败
- **WHEN** 进程处理该错误
- **THEN** 标准错误包含 `START_FAILED` 和失败环节，无 `READY`，进程非零退出
- **AND** 已启动的线程全部结束，已分配的监听资源释放，同一端口可再次绑定

### Requirement: 停机使用统一的两秒排空期限

运行中的进程 SHALL 在首次处理 `SIGINT` 或 `SIGTERM` 时发起一次停机。停止接入与读取，只尝试发送停机前已排队的字节。所有连接共享从该时刻起算的 2 秒单调时钟期限，排空即可提前关闭，到期关闭剩余连接。重复信号不能延长期限。正常停机以 0 退出，包含到期强制关闭慢连接的情况。

#### Scenario: AC-05 已排队字节发完后提前退出
- **GIVEN** 已确认一段回显数据排队等待可写，接收方能够在期限内继续读取
- **WHEN** 收到停机信号且各连接进入排空状态，接收方恢复读取
- **THEN** 不再接入新连接或读入新请求，已排队数据按原顺序发送，后续写入没有回显
- **AND** 队列清空即关闭连接并结束进程，不额外等待满 2 秒

#### Scenario: AC-06 持续慢读与重复信号不能推迟停机
- **GIVEN** 两条连接有未发送数据且持续不可写，另一条连接可立即排空
- **WHEN** 首次处理 `SIGTERM` 后 1 秒又收到 `SIGINT`
- **THEN** 健康连接正常排空，无需等待慢连接
- **AND** 首次停机满 2 秒时停止所有剩余发送尝试，丢弃仍未发出的数据并关闭连接，不按连接累加等待时间，不重置期限

#### Scenario: AC-07 空闲停机和同端口重启
- **GIVEN** 服务已就绪，分别覆盖无连接及有过回显的情况
- **WHEN** 以 `SIGINT` 或 `SIGTERM` 正常停机，等待该进程退出后立即指定原端口重启
- **THEN** 旧进程退出码为 0，所有工作线程已结束
- **AND** 新进程在同一地址和端口报告就绪并完成独立回显，不需要等待旧连接超时

### Requirement: 显式启动本机 RTMP 推流服务

StreamRelay SHALL 在显式选择 `--rtmp`（或 `--role origin`）且所有参数合法时启动 RTMP 推流与 HTTP-FLV/HLS 播放服务；默认监听 IPv4 回环地址 `127.0.0.1`，并支持可选参数 `--listen <ipv4>` 指定媒体监听绑定的 IPv4 地址（接受合法点分十进制 IPv4 字面量，如 `127.0.0.1`、本机网卡 IP、`0.0.0.0`）。支持十进制整数参数 `--port`（0 至 65535，默认 1935）、`--http-port`（0 至 65535，默认 8080）、`--workers`（1 至 32，默认 2）、`--idle-timeout-ms`（默认 30000）与 `--write-timeout-ms`（默认 5000）。两个超时值均允许 1 至 3600000 毫秒。端口 0 表示由系统分配。缺值、重复、越界、`--listen` 非合法 IPv4 字面量、未知选项或启动任一监听端口失败 MUST 打印 `START_FAILED <原因>` 并以非零状态码退出，不得报就绪。

#### Scenario: AC-15 启动 RTMP 服务并报告真实就绪地址
- **GIVEN** 使用 `streamrelay --rtmp --port 0 --http-port 0 --workers 2` 或 `streamrelay --rtmp`（未传 `--listen`）
- **WHEN** 双监听成功且所有工作线程已可接收连接
- **THEN** 标准输出及时刷新且仅报告一次 `READY` 就绪行，依次包含 `rtmp://127.0.0.1:<port>` 与 `http://127.0.0.1:<port>`，其中 `--port 0` 与 `--http-port 0` 分配非零端口，省略时分别为 `1935` 与 `8080`
- **AND** 客户端读到该行即可通过 `127.0.0.1` 建立 TCP 连接并开始 RTMP 握手或 HTTP-FLV 拉流，无需额外等待，且非回环本机地址上无对应监听（传 `--listen 0.0.0.0` 除外）

#### Scenario: AC-16 缺少 --rtmp 或传入旧 --echo 均报参数错误
- **WHEN** 缺少 `--rtmp` 或 `--role`、传入已移除的 `--echo`、选项未知或重复、值缺失，或数值包含符号、非数字、越界或溢出，或 `--listen` 不是合法 IPv4 字面量（如 `localhost`、`999.1.1.1`、`0x7f000001`、`::1`、空字符串、带首尾空格）
- **THEN** 进程不监听，不打印 `READY`，以非零状态退出
- **AND** 标准错误包含 `START_FAILED` 和出错选项或缺失模式的原因，不静默回退到默认监听地址

#### Scenario: AC-13 双端口启动就绪行与独立重启
- **GIVEN** 本机回环端口空闲
- **WHEN** 执行 `./build/server/streamrelay --rtmp --port 0 --http-port 0`
- **THEN** 标准输出及时刷新且打印唯一一行 `READY` 就绪行，依次包含 `rtmp://127.0.0.1:<port>` 与 `http://127.0.0.1:<port>`（分别对应 `--port` 与 `--http-port` 绑定的实际端口）
- **AND** 收到 `SIGINT` 或 `SIGTERM` 后在 2 秒期限内干净退出（退出码 0），两个端口均可立即再次绑定

#### Scenario: AC-14 任一端口占用或参数非法 Fail-Fast
- **GIVEN** `--http-port` 指定的端口已被占用，或传入非法/重复/越界的 `--http-port` 参数，或在同一 `--listen` 地址上 `--port` 与 `--http-port` 指定相同的非零端口导致第二路绑定冲突
- **WHEN** 启动服务
- **THEN** 进程打印 `START_FAILED <原因>`（含失败监听的地址/端口信息）并以非零状态退出，不打印 `READY` 行，不泄漏已打开的另一监听 fd（同一端口随后可立即被其他进程绑定）

### Requirement: 可配置媒体监听地址与控制面回环隔离

Origin 与 Edge 的媒体监听 SHALL 支持 `--listen <ipv4>`（默认 `127.0.0.1`），`READY` 行报告实际绑定地址；绑定 `0.0.0.0` 时本机回环与本机非回环 IPv4 均可访问媒体端口。控制接口 `--control-port` MUST 始终只绑定 `127.0.0.1`。

#### Scenario: AC-17 指定非回环本机 IPv4 仅在该地址监听且控制接口仍回环
- **GIVEN** Linux 本机存在非回环 IPv4 地址 `A`（如 WSL `eth0` 地址），并在 `127.0.0.1` 上预选一个空闲非零端口 `Pc`
- **WHEN** 以 `--rtmp --listen A --port 0 --http-port 0 --control-port Pc --control-token <ctl>` 启动 Origin
- **THEN** `READY` 行包含 `rtmp://A:<p1>` 与 `http://A:<p2>`，通过 `A` 可完成 RTMP 推流与 HTTP-FLV 播放
- **AND** 通过 `127.0.0.1:<p1>`、`127.0.0.1:<p2>` 连接均被拒绝（connection refused），通过非回环地址 `A:<Pc>` 连接控制接口失败而通过 `127.0.0.1:<Pc>` 成功

#### Scenario: AC-18 绑定 0.0.0.0 同时接受回环与非回环媒体连接
- **GIVEN** Linux 本机存在非回环 IPv4 地址 `A`
- **WHEN** 分别以 `--rtmp --listen 0.0.0.0 --port 0 --http-port 0` 和 `--role edge --origin <上游HTTP> --listen 0.0.0.0 --http-port 0` 启动
- **THEN** Origin 的 `READY` 行报告 `rtmp://0.0.0.0:<p1> http://0.0.0.0:<p2>`，Edge 的 `READY` 行报告 `http://0.0.0.0:<p>`，且对应端口均非 0
- **AND** 通过 `127.0.0.1` 与 `A` 均能连接对应媒体端口（推流、播放或 Edge 拉流成功）；Edge 模式传入 `--port` 仍报错退出

#### Scenario: AC-19 绑定不可用地址时 Fail-Fast 且不残留监听
- **GIVEN** 选择一个本机未配置且非回环的 IPv4 地址 `U`（如 `192.0.2.123`，TEST-NET-1）或已被占用的 `<A, P>`
- **WHEN** 分别以 `--listen U` 或在地址 `A` 上占用 `P` 后令 `--http-port P`（`--listen A --port 0`）启动
- **THEN** 进程非零退出，标准错误含 `START_FAILED` 与绑定失败原因，标准输出无 `READY`
- **AND** 先成功的另一监听端口在进程退出后可立即重新绑定，原占用者监听不受影响
