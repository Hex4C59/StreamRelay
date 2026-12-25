# Design: add-configurable-listen-address

## 1. 背景与问题根因

### 1.1 监听写死回环
`src/net/server.cpp` 中 `bind_loopback(port, ...)` 把 `sin_addr.s_addr` 写死为 `htonl(INADDR_LOOPBACK)`，`READY` 行硬编码打印 `"127.0.0.1"`。`Options` 没有监听地址字段。

### 1.2 仅放开绑定会产生 vhost 错位（代码证据）
- `src/protocol/rtmp/stream_key.cpp:108`：`lower_host != "127.0.0.1" && lower_host != "localhost"` 时 `vhost = lower_host`。
  - 例 1：主播向 `rtmp://192.168.1.20:1935/live` 推 `demo`，服务端流键是 `192.168.1.20/live/demo`；观众用 `http://127.0.0.1:8080/live/demo.flv` 拉流，流键是 `__defaultVhost__/live/demo` → 404。
  - 例 2：主播向 `rtmp://<域名>:1935/live` 推流，Edge 回源请求 `GET /live/demo.flv` 且 `Host: <origin-ip>:<port>`，Origin 按 `Host` 算出的 vhost 是 `<origin-ip>`，与推流时的 `<域名>` 不一致 → 回源 404。
- 这也是现有 `tests/process_test.py::test_m31_origin_edge_relay_and_grace` 只在回环 IP 下能跑通的原因之一。

## 2. 方案选择

### 决策 A：`--listen <ipv4>` 单地址参数（Origin/Edge 通用），不做 `--rtmp-listen`/`--http-listen` 拆分
- 范围：Origin 同时监听 RTMP 与 HTTP，二者共用 `--listen`；Edge 只监听 HTTP，同样用 `--listen`。
- 备选：RTMP 与 HTTP 分别配置监听地址。代价是多两组参数组合与冲突校验，而当前需求（同机或跨机分发）用同一个地址或 `0.0.0.0` 即可覆盖，拆分会增加无收益的复杂度。如未来确有需求再按 Spec + TDD 单独提案。

### 决策 B：IP 字面量（IPv4/IPv6）与 `localhost` 统一归到 `__defaultVhost__`，域名保留 `vhost`
- 规则：先剥离 scheme、端口（支持 IPv6 `[...]` 方括号）、查询参数并小写化；然后判断主机是否为 `localhost` 或 IP 字面量（`inet_pton(AF_INET, ...)` 或 `inet_pton(AF_INET6, ...)` 成功）。
  - 是 → `vhost = kDefaultVhost`（`__defaultVhost__`）。
  - 否 → 沿用现有校验（非空、不含 `..`、无禁用字符）后 `vhost = lower_host`（如 `example.com`）。
- 端口剥离修正：当前代码 `authority.rfind(':')` 会把 `[2001:db8::1]:1935` 截坏；改为若 `authority` 以 `[` 开头，只接受 `[<ipv6>]` 或 `[<ipv6>]:<port>` 形式，提取方括号内的地址；否则按最后一个 `:` 剥离端口，并拒绝残余主机部分含 `:` 或空白/控制字符的值。
- 备选 1：所有请求都忽略 Host/tcUrl 的 vhost，永远用 `__defaultVhost__`。拒绝：会废除现行规格 `rtmp-ingest` 明确保留的域名 vhost 隔离（`AC-10` 中 `example.com` 独立 vhost），破坏向后兼容性。
- 备选 2：保持 IP 作为 vhost，要求 LiveMesh 与票据都改用 IP vhost。拒绝：LiveMesh 适配器（`streamrelay.go` `streamKey()`）与全部既有票据、测试都固定使用 `__defaultVhost__/live/...`；且推流 IP 与拉流 IP（如 NAT/双网卡）不同就会错位。IP 归一到 `__defaultVhost__` 使部署方无需关心客户端用哪个网卡地址访问。

### 决策 C：HTTP `Host` 头严格校验
- `HttpRequestParser` 当前遇到重复 `Host` 直接以后一个覆盖前一个（`req.host = ...`），也不拒绝含空格或控制字符的 Host。改为：
  - 重复出现 `Host`（大小写不敏感）→ 返回 `kError`（HTTP 400）。
  - `Host` 值若为空且非空值场景不合法（HTTP/1.1 要求 Host，但现有测试存在无 Host 请求：保留“缺省 Host 头时用 `127.0.0.1`”的既有兼容行为；一旦显式出现 `Host` 头则值 trim 后必须非空，且不含控制字符、空格、逗号、`@`、`/`、`?`、`#`）→ 否则 `kError`。
  - 带端口的 Host 校验端口部分：冒号后若非空必须为纯数字且 1–65535（或允许 0？统一 0–65535 纯数字，解析后忽略端口号参与 vhost，非法端口如 `127.0.0.1:abc` 返回 400）。这同时让 `normalize_http_stream_key` 与 `normalize_stream_key` 对畸形 `Host` 一致拒绝。

### 决策 D：`--listen` 参数解析与 `bind()` / `READY` 行为
- `Options` 新增 `std::string listen_address = "127.0.0.1";`（默认构造保持原行为，已有 `Options{}` 单测不受影响）。
- `main.cpp` 解析 `--listen`：必须用 `inet_pton(AF_INET, text, ...)` 且字符串非空、无空格（`inet_pton` 本身不接受前导零八进制歧义形式之外的非标准写法；额外显式拒绝空串与非 4 段点分形式，可通过 `inet_pton` 成功后比较标准输出确保严格）。仅接受 IPv4 字面量，拒绝 `localhost`、`::`、`::1`（含 IPv6 回环，避免双栈语义歧义，需要 IPv6 监听不在本次范围）。重复 `--listen` 由 `seen` 集合拒绝。
- Origin 与 Edge 都允许 `--listen`（Edge 只影响 HTTP 监听）。`--port` 在 Edge 模式仍禁止（沿用现行契约）。
- `server.cpp` 将 `bind_loopback` 改为 `bind_address(const std::string& ipv4, std::uint16_t port, ...)`，内部用 `inet_pton` 填入 `sin_addr`。捕获 `bind` 异常并补充 `listen <ipv4>:<port> failed: ...` 上下文再抛出。
- `READY` 行直接输出 `options.listen_address`（即绑定地址），端口为 `getsockname` 返回的实际端口。绑定 `0.0.0.0` 时 `READY` 打印 `0.0.0.0`，测试程序可连接 `127.0.0.1` 或本机网卡 IP。
- 控制接口 `ControlServer` 不动 `INADDR_LOOPBACK` 硬编码。

### 决策 E：IPv6 上游回源地址解析兼容（小改，顺手补齐）
- `parse_origin_endpoint` 当前拒绝 `:` 出现在 host 中，导致 IPv6 上游无法写。本变更扩展支持 `[<ipv6>]:<port>`，仅做解析与 `resolve` 兼容（若改动大则降级为明确报错非本次范围；评估：`http_flv_upstream.cpp` 的 `resolve_ipv4` 改 `AF_UNSPEC` 存 `sockaddr_storage` 改动约 20 行，风险低，纳入）。

## 3. 线程归属与资源生命周期

- 监听地址解析发生在 `main()` / `serve()` 主线程初始化阶段，无任何跨线程共享状态变化。
- socket 创建、`bind`、`listen` 都在 `serve()` 拉起 Worker 线程之前完成；任一步失败 RAII `Fd` 自动关闭已打开的 RTMP/HTTP 监听 socket 和控制监听 socket，Worker 尚未启动或已在 `try/catch` 中清理。
- 不新增线程、不修改事件循环与分发逻辑，内存池与连接上限不变。

## 4. 验证方法

- 单元测试（`rtmp_tests`、`flv_tests`）：IPv4（含非 127、带端口、`0.0.0.0`）、IPv6 字面量（方括号）、`localhost` 大小写映射到 `__defaultVhost__`；域名映射独立 vhost；重复 Host / 非法 Host 返回 400。
- 黑盒进程测试（新增 `tests/listen_address_test.py` 注册 CTest `listen_address_lifecycle`，与既有 `process_test.py` 解耦避免拖慢原套件）：
  - 动态读取本机非回环 IPv4（遍历 `socket.getaddrinfo(socket.gethostname(), ...)` 或 UDP connect 探测 + `ip -4` 枚举，排除 `127.*`，若环境确实无非回环 IP 则明确跳过对应子场景并打印原因——WSL 环境已确认有 `172.20.x.x`）。
  - AC-17：绑 `A` 后 `127.0.0.1` 连接拒绝、`A` 推流播放成功、控制接口只绑 `127.0.0.1`。
  - AC-18：`0.0.0.0` 下 `127.0.0.1` 与 `A` 均可 RTMP 推流 + HTTP-FLV 拉流（且推流 `tcUrl` 用 `A`、拉流用 `127.0.0.1` 命中同一流键！）。
  - AC-19：`192.0.2.123` 不可绑定地址与端口冲突的 Fail-Fast 与端口释放。
  - 跨角色非回环回源：`--listen A` Origin + 指向 `A` 的 Edge，主播推 `tcUrl=rtmp://A:...`，观众拉 Edge，验证跨地址流键一致（为变更二铺垫）。
- 全量回归：`debug`、`release`、`asan-ubsan`、`tsan` 四套 CTest 及 `build/server` 独立构建进程测试。
