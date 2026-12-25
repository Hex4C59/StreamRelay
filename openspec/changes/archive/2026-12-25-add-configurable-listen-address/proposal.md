# Proposal: add-configurable-listen-address (M3 后补充：跨机监听与 IP 流键归一)

**状态**　Accepted（开发者于 2026-12-25 验收并授权同步正式规格与归档，归档位置 `openspec/changes/archive/2026-12-25-add-configurable-listen-address/`）

## Why

StreamRelay 已完成 M0–M3.2 与媒体鉴权验收，但 RTMP 推流端口与 HTTP-FLV/HLS 播放端口仍写死绑定 `127.0.0.1`，操作者无法让同一局域网或跨物理机的客户端连接。直接给监听加上地址参数还不够：现行流键规范化把 URL 中除 `127.0.0.1`/`localhost` 之外的主机名都当作独立 `vhost`，因此用非回环 IP（例如 `192.168.x.x`）推流得到的流键是 `<ip>/live/demo`，而边缘回源请求（`GET /<app>/<stream>.flv`，Host 为上游 IP）也会按该 Host 推导流键。一旦主播通过域名或不同 IP 推流、观众或 Edge 通过另一个 IP 拉流，流键就会错位。

本变更让媒体监听地址可配置、默认仍为回环安全值，并把 IP 字面量（IPv4/IPv6）统一归入默认虚拟主机 `__defaultVhost__`（域名仍作为独立 `vhost`），同时保持控制接口仅监听回环地址。

## What Changes

1. **监听地址参数与绑定（`src/main.cpp`、`src/net/server.hpp/.cpp`）**
   - 新增 `--listen <ipv4>`（默认 `127.0.0.1`），作为 RTMP（Origin）与 HTTP 媒体监听共用的绑定地址；提供 `--listen` 时不允许在 Origin 之外使用（Edge 仅监听 HTTP，同样允许 `--listen`）。
   - 扩展 `--origin` 接受 IPv6 字面量 `[addr]:port` 写法（回源连接侧 `parse_origin_endpoint` 兼容 IPv6）。
   - 绑定失败（地址非本机、端口被占用、非法 IP 字符串）时输出含监听地址与端口上下文的 `START_FAILED <原因>` 并非零退出，不输出 `READY`；部分监听成功时释放全部已打开监听 fd。
   - `READY` 行中的地址改为实际绑定地址与端口：`--listen 0.0.0.0` 输出 `0.0.0.0:<port>`（语义为任意地址可达，同时仍可通过 `127.0.0.1` 与本机非回环 IP 访问）；指定具体 IP（如 `192.168.x.x`）时只在该地址监听，`127.0.0.1` 不可连（除非该地址本身就是 `127.0.0.1`）。
   - `--control-port` 控制接口保持硬编码绑定 `127.0.0.1`，不受 `--listen` 影响。

2. **IP 字面量与默认虚拟主机归一（`src/protocol/rtmp/stream_key.cpp`、`src/protocol/flv/http_session.cpp`）**
   - `tcUrl` 与 HTTP `Host` 头中的主机部分解析后，凡属于合法 IP 字面量（IPv4 点分十进制或 IPv6），统一映射为 `kDefaultVhost`（`__defaultVhost__`）；`localhost`（含大小写）同样映射为 `__defaultVhost__`。
   - 非 IP 的域名主机继续小写化后作为独立 `vhost`（如 `example.com`），保持多虚拟主机隔离能力。
   - `HttpRequestParser` 拒绝重复 `Host` 头及含空白/控制字符的畸形 `Host` 值（返回 `400`），避免歧义 Host 绕过票据流键绑定。

## Non-Goals

- 不做 HTTPS/TLS 监听、不做多网卡多地址分别监听（只支持单一 `--listen` 地址或 `0.0.0.0`）。
- 不改变域名 `vhost` 的隔离语义，不引入配置文件解析器。
- 不做鉴权 Origin–Edge 回源（属于紧随其后的 `add-authenticated-origin-relay` 变更）。
- 不修改 LiveMesh 代码（跨机时由部署方把 LiveMesh `--publish-base` / `--play-base` 配成 StreamRelay 的可达地址即可）。
- 不把控制接口暴露到非回环地址。

## Impact

- **对外契约变化**：
  - 新增启动参数 `--listen <ipv4>`，默认值 `127.0.0.1`，既有不传 `--listen` 的命令行与 `READY` 行输出完全不变。
  - **行为变更（兼容性说明）**：此前 `rtmp://192.168.1.10:1935/live` 或 `Host: 192.168.1.10:8080` 的流键 vhost 是 `192.168.1.10`，现在归一到 `__defaultVhost__`。影响面：以非回环 IP 推流后登记票据时 `stream_key` 统一写 `__defaultVhost__/live/<name>`（与 LiveMesh 适配器硬编码的 `__defaultVhost__/live/<live_id>` 一致）；域名 `vhost` 不受影响。LiveMesh 默认 `--publish-base`/`--play-base` 使用 `127.0.0.1`，不受此变化影响；跨机部署时把 `--publish-base`/`--play-base` 设为媒体服务器的 IP 即可与 `__defaultVhost__` 票据对齐。
- **受影响现行规格**：`server-lifecycle`、`rtmp-ingest`（增量修订 `AC-10` 及 vhost 条款，保留原 AC 编号并新增 `AC-17`–`AC-20`）。
- **代码与测试**：`src/main.cpp`、`src/net/server.{hpp,cpp}`、`src/protocol/rtmp/stream_key.cpp`、`src/protocol/flv/http_session.cpp`、`tests/rtmp_test.cpp`、`tests/flv_test.cpp`、`tests/process_test.py`（或新增独立进程测试文件注册进 CTest，便于单独超时与定位）、`README.md`、`ARCHITECTURE.md`、`ROADMAP.md`。
- **跨项目**：不涉及 LiveMesh 代码修改；跨机联调属于独立部署配置核对，验收时与 StreamRelay 单机独立验收分开记录。
