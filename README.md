# StreamRelay · 高性能多协议流媒体分发与边缘回源服务器

## C4.4～C4.6 回环授权与多流验证

[独立四预设与五端联合报告](docs/rtc-multistream.md)给出接口、隔离复跑方法与实测结果。暂存视频放行时的非阻塞发送已补上有界重试，同场景复验通过。C4.4～C4.6 已于 2026-12-28 验收并归档。

[归档任务记录](openspec/changes/archive/2026-12-28-verify-rtc-multistream/tasks.md)与[归档方案](openspec/changes/archive/2026-12-28-verify-rtc-multistream/design.md)区分独立进程测试与下游联合实测。客户端无需链接媒体服务器。新旧版本切换前排空旧票，旧版登记的票没有分组。

在原有带 X-Control-Token 的回环 HTTP 控制口，POST /control/v1/grants 可选表单字段 `scope`，长度 1～128，仅允许英文字母、数字和 `_.:-`。相同票不能换组。POST /control/v1/grants/revoke-group 仅接受单个 scope，按完整值匹配，响应 revoked 和 closed 分别为首次标记撤销数、已投递的关闭请求数。重复操作返回零。GET /control/v1/grants/stats 可选同名查询参数，返回 active、revoked、expired、各用途有效数及 rtc_endpoints。未分组票只支持按票撤销。无通配符或批量全选。

面向 Linux 的 C++17 直播服务器，参考 SRS 和 ZLMediaKit 的核心链路。目标是一次接入 H.264/AAC 直播流，向多路 HTTP-FLV 和 HLS 观众分发，并让边缘节点按需从源站拉流。协议解析与封装全部手写，禁止调用 FFmpeg 命令行或使用外部流媒体库代替实现。

**M0–M3.2 独立里程碑全部验收归档**　Linux 主程序支持 Origin（`--rtmp` / `--role origin`）与 Edge（`--role edge --origin <host:port>`）两种部署模式：Origin 接收 RTMP 推流并经有界分级内存池（`64 MiB` 硬上限）、H.264/AAC 解帧与 GOP 缓存在同一 `--http-port` 上并行提供基于 `sendmsg` 零拷贝分散写的 HTTP-FLV（含慢读高低水位 `128 KiB / 512 KiB` 按 GOP 跳帧恢复与 `2 MiB` 硬上限/超时隔离）与手写 188 字节 MPEG-TS 内存 HLS 播放；Edge 仅监听 `--http-port`，实现按需回源、Singleflight 合并、并发上限控制、退避抖动、宽限期重入与旧代次隔离；经 M3.2 自研 `epoll` 压测工具实测，单流 1,000 路持续读流稳定出口 `1008.24 Mbps`、RSS 峰值 `13.46 MiB`、TTFF P95 `7.81 ms`，Origin-Edge 千级并发回源建连数严格为 `1`。

[基线记录](docs/baseline.md) · [开发制度](docs/development.md) · [恢复 OpenSpec](docs/development.md#恢复本地工具) · [路线图](ROADMAP.md) · [M1.5 验收报告](docs/m1.5-acceptance.md) · [M3.2 调优报告](docs/m3.2-tuning-report.md) · [进程生命周期规格](openspec/specs/server-lifecycle/spec.md) · [TCP 连接规格](openspec/specs/tcp-connections/spec.md) · [RTMP 推流规格](openspec/specs/rtmp-ingest/spec.md) · [媒体与 GOP 缓存规格](openspec/specs/media-gop-cache/spec.md) · [HTTP-FLV 播放规格](openspec/specs/http-flv-playback/spec.md) · [内存池与慢读恢复规格](openspec/specs/memory-pool-and-slow-reader/spec.md) · [HLS 播放规格](openspec/specs/hls-playback/spec.md) · [边缘回源规格](openspec/specs/edge-origin-relay/spec.md) · [容量压测规格](openspec/specs/capacity-loadtest/spec.md)

StreamRelay 独立构建和运行。下游应用边界见[架构设计](ARCHITECTURE.md#与业务应用的边界)。

## 在 Linux 下编译和运行

在项目根目录执行。WSL 可先执行 `cd /mnt/e/Projects/AudioVideo/StreamRelay`。所有构建均需 OpenSSL 3.0+ 的开发头文件、SSL 和 Crypto 库。开发预设还需要 CMake 3.21+、GNU Make、GCC 和 Python 3.8+。TLS 进程测试用 `openssl` 命令生成临时证书。每个新终端先将 `CACHE_ROOT` 设为源码树外的绝对目录（原生 Linux 可用 `export CACHE_ROOT="$HOME/.cache"`）。以下命令使用同一终端，预设在未设置缓存根时不可用。

```sh
export CACHE_ROOT=/mnt/e/Cache  # WSL
export SR_BUILD="$CACHE_ROOT/Build/StreamRelay"
bash tools/prepare_googletest.sh
cmake --preset debug
cmake --build --preset debug --parallel 4
ctest --preset debug
"$SR_BUILD/debug/streamrelay" --rtmp --port 1935 --http-port 8080
```

等待唯一一行 `READY`，依次包含 RTMP 推流监听地址（默认 `127.0.0.1:1935`）和 HTTP-FLV 播放监听地址（默认 `127.0.0.1:8080`）。指定 `--listen` 时，`READY` 报告实际绑定地址（如 `--listen 0.0.0.0` 输出 `0.0.0.0:<port>`，此时回环与本机非回环网卡地址均可连接）。随后：

- **RTMP 推流（OBS Studio）**：选择自定义 RTMP 服务，地址指向本机回环 `1935` 端口的 `/live` 应用，推流码填 `demo`（可带查询参数如 `demo?token=xxx`，日志自动脱敏）。
- **HTTP-FLV 播放（VLC / flv.js）**：使用 HTTP 协议请求本机回环 `8080` 端口的 `/live/demo.flv`（与推流共享规范化流键 `__defaultVhost__/live/demo`；查询参数与 `.flv` 后缀不影响流键匹配）。
- **HLS 播放（VLC / Safari / hls.js）**：在同一 `8080` 端口请求 `/live/demo.m3u8`（或 `/live/demo/index.m3u8`），服务端按 2 秒目标片长在 IDR 边界切分内存 188 字节 MPEG-TS 片段（`/live/demo/<seq>.ts`，`video/mp2t`），M3U8 滑动窗口默认 5 片、淘汰宽限 3 片、单片硬上限 `8 MiB`，跨重新发布自动输出 `#EXT-X-DISCONTINUITY` 且不写 `#EXT-X-ENDLIST`。
- **支持编码**：视频 H.264（AVC），音频 AAC（含 `AudioSpecificConfig` 与裸帧）；Script Tag 自动剥离 RTMP 前导 `@setDataFrame`，直接从 `onMetaData` 输出。
- **实测客户端版本**：OBS Studio `33.0.3`（x264 CBR 2500 kbps / 720p30 / 2 s GOP / AAC 160 kbps 48 kHz）、VLC `3.0.24 Vetinari`、flv.js `1.6.2`（Chrome `159.0.8154.108`），详见 [M1.5 实机验收报告](docs/m1.5-acceptance.md)。

按 Ctrl+C 或向该进程发 SIGTERM 停止，退出码为 0。再指定刚才的端口即可重启。启动失败时检查标准错误，无需手动清理端口。

将 `debug` 换成 `release`、`asan-ubsan` 或 `tsan` 可独立复测。后两套需要 Clang 及对应运行库。只构建服务时可使用 CMake 3.16+，无需测试工具。

```sh
cmake -S . -B "$SR_BUILD/server" -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build "$SR_BUILD/server" --parallel 4
"$SR_BUILD/server/streamrelay" --rtmp --workers 2 --port 0 --http-port 0
```

## 启动参数

支持 Origin 与 Edge 两种模式：Origin 模式需显式指定 `--rtmp` 或 `--role origin`；Edge 模式需指定 `--role edge --origin <host:port>`（仅监听 `--http-port`，不监听 RTMP 端口）。缺值、重复、越界、角色冲突或未知选项均以 `START_FAILED` 非零退出。

| 参数 | 范围 | 默认值 |
| --- | --- | --- |
| `--role` | `origin` 或 `edge`（`--rtmp` 等价于 `--role origin`） | `origin` |
| `--origin` | `<host:port>` 或 IPv6 `<[addr]:port>`（仅 Edge 模式必填，端口 1 至 65535） | 无 |
| `--origin-grace-ms` | 50 至 300000（Edge 无人观看宽限期毫秒） | 5000 |
| `--origin-max-concurrent` | 1 至 1024（Edge 节点最大并发回源路数） | 64 |
| `--port` | 0 至 65535，0 自动分配（Origin RTMP 推流端口） | 1935 |
| `--http-port` | 0 至 65535，0 自动分配（HTTP-FLV / HLS 播放端口） | 8080 |
| `--listen` | 规范点分十进制 IPv4 字面量（Origin RTMP/HTTP 与 Edge HTTP 共用绑定地址，不支持主机名或 IPv6） | `127.0.0.1` |
| `--workers` | 1 至 32 | 2 |
| `--idle-timeout-ms` | 1 至 3600000 | 30000 |
| `--write-timeout-ms` | 1 至 3600000 | 5000 |
| `--control-port` | 1 至 65535，仅回环监听，须与 `--control-token` 同时提供 | 无（关闭媒体鉴权） |
| `--control-token` | 非空字符串，也可由 `STREAMRELAY_CONTROL_TOKEN` 提供 | 无（关闭媒体鉴权） |
| `--rtc-port` | 0 至 65535，0 自动分配；须与 `--control-port` / `--control-token` 同时提供，UDP 监听与 `--listen` 同地址 | 无（关闭 RTC） |
| `--rtc-idle-timeout-ms` | 1 至 3600000，仅可与 `--rtc-port` 同时使用（RTC 端点空闲超时毫秒） | 30000 |
| `--origin-relay-token` | 非空不透明票据（仅 `--role edge` 可用，由 Origin 以 `purpose=relay` 登记） | 无（回源不带凭据） |
| `--origin-tls` | 仅 Edge，显式启用 TLS 回源，必须同时提供 `--origin-ca` | 关闭 |
| `--origin-ca` | 仅 Edge TLS，CA PEM 文件路径 | 无 |
| `--origin-server-name` | 仅 Edge TLS，证书服务名或 IP 校验目标；省略时使用 `--origin` 主机 | `--origin` 主机 |
| `--grant-state` | 仅与控制面一起使用的票据状态文件路径；保存摘要和授权元数据，不保存票据原文 | 关闭持久化 |

启用 `--control-port` 与 `--control-token`（或仅设置环境变量配合 `--control-port`）后，RTMP 发布需携带 `publish` 票据，HTTP-FLV 与 HLS 播放列表/分片需携带 `watch` 票据（`?token=...` 查询参数，不参与流键规范化），Edge 回源 HTTP-FLV 可使用 `relay` 票据（`X-Relay-Token` 请求头，见下文“鉴权模式下的 Origin–Edge 回源”一节）。控制接口仅监听 `127.0.0.1:<control-port>`，所有请求需带 `X-Control-Token`，绑定失败时进程以非零状态退出。控制面接口与错误语义见[媒体访问控制规格](openspec/specs/media-access-control/spec.md)。

```sh
"$SR_BUILD/debug/streamrelay" --rtmp --port 1935 --http-port 8080 \
  --control-port 1985 --control-token ctl-secret
# 登记票据（expires_at_ms 为 Unix epoch 毫秒）
curl -X POST -H 'X-Control-Token: ctl-secret' \
  --data-urlencode 'token=<opaque-ticket>' \
  --data-urlencode 'stream_key=__defaultVhost__/live/demo' \
  --data-urlencode 'purpose=publish' \
  --data-urlencode "expires_at_ms=$(( $(date +%s%3N) + 900000 ))" \
  http://127.0.0.1:1985/control/v1/grants
# 查询真实流状态（publishing / generation / ready / subscribers）
curl -H 'X-Control-Token: ctl-secret' \
  --get --data-urlencode 'stream_key=__defaultVhost__/live/demo' \
  http://127.0.0.1:1985/control/v1/streams
# 续期仍有效的票据，不改变流键、用途或分组
curl -X POST -H 'X-Control-Token: ctl-secret' \
  --data-urlencode 'token=<opaque-ticket>' \
  --data-urlencode "expires_at_ms=$(( $(date +%s%3N) + 1800000 ))" \
  http://127.0.0.1:1985/control/v1/grants/renew
# 撤销票据并关闭其活动连接
curl -X POST -H 'X-Control-Token: ctl-secret' \
  --data-urlencode 'token=<opaque-ticket>' \
  http://127.0.0.1:1985/control/v1/grants/revoke
```

未配置控制参数时，发布与播放入口保持原有开放行为，控制接口不监听，且不会创建状态文件。配置 `--grant-state /var/lib/streamrelay/grants.state` 后，登记、续期、撤销和到期清扫会以临时文件写入、`fsync` 后原子替换。状态文件建议由服务用户预先创建并设置 `0600` 权限，备份时只复制已完成替换的正式文件。文件缺失、截断、篡改、字段越界或校验失败会以 `START_FAILED` 退出。可用下面的命令创建受保护的空状态文件：

```sh
umask 077
printf 'STREAMRELAY_GRANTS_V1\nCOUNT 0\nCHECKSUM f1c5ef260f07188b000ee943320bccb22c8af47c91f45fba6793ebc46b0e94e0\n' \
  > /var/lib/streamrelay/grants.state
chmod 600 /var/lib/streamrelay/grants.state
```

状态文件只保存 SHA-256 票据摘要、流键、用途、分组、到期和撤销标记，无法从文件恢复票据原文。旧版本不识别该格式，回滚前应停服务并保留状态文件副本。

续期接口 `POST /control/v1/grants/renew` 只接受 `token` 与新的 `expires_at_ms`，控制令牌错误仍返回 `403`。票据不存在、已过期、已撤销或新到期时间没有延长当前期限时返回 `403`，成功响应只返回新的到期时间，不回显票据。

### 最小 RTP/SFU 转发（可选）

提供 `--control-port` / `--control-token` 与 `--rtc-port <port>` 后，StreamRelay 额外监听 `--listen` 地址上的 UDP 端口，并在 `READY` 行追加 `rtc.udp://<host>:<port>`。RTC 入口沿用控制面票据：先向 UDP 端口发送 `HELLO <stream_key> <token> publish|listen\n`，分别对应 `purpose=rtc_publish` 与 `purpose=rtc_listen`，成功返回 `HELLO_OK\n`，校验失败返回 `HELLO_DENIED\n` 或静默丢弃；票据用途与 `publish` / `watch` / `relay` 严格隔离。同一地址重复发送相同参数的 `HELLO` 幂等返回 `HELLO_OK\n`（不新增会话、不重复扇出），参数不同仍 `HELLO_DENIED\n`；另一地址以有效 `rtc_publish` 票据 `HELLO` 会接管同流键，旧发布端点立即移除，`generation` 递增、计数归零，旧票据不撤销。之后发布端发送 RFC 3550 RTP 包（版本 2，PT 96 H.264 / PT 97 AAC），StreamRelay 原样扇出给同 `stream_key` 的已授权订阅端，不做 ICE/DTLS/SRTP/SDP、混流或转码。

服务端按 `keepalive_interval`（默认 1 秒）向活动端点发送 `KEEPALIVE\n`；已登记端点发送 `PING\n` 刷新活跃并收到 `PONG\n`（未知地址静默丢弃）。超过 `--rtc-idle-timeout-ms`（默认 30000）未活跃的端点被移除并尽力收到一次 `TIMEOUT\n`，其票据不被撤销，可原票据重新 `HELLO`；票据撤销或自身到期则立即清除对应端点，旧票据 `HELLO` 得到 `HELLO_DENIED\n`。`GET /control/v1/rtc/sessions?stream_key=...` 返回 `publishers`、`subscribers`、`receiving`、`generation`、`rtp_packets`、`dropped`；无活动端点的流状态归零。测试对端见 `tools/rtc_peer.py`（`--ping-interval-ms` 发送 `PING` 保活）。现行规格见 [rtp-sfu-forwarding](openspec/specs/rtp-sfu-forwarding/spec.md)，验收记录分为[最小转发](openspec/changes/archive/2026-12-25-add-rtp-sfu-forwarding/tasks.md)与[会话和撤权可靠性](openspec/changes/archive/2026-12-26-harden-rtc-session-reliability/tasks.md)。

#### RTC 反馈（C4.3）

同一 UDP socket 先识别文本，再按第二字节完整值 192～223 分流 RTCP，带 Marker 的 RTP 仍是 224/225。每个数据报只收一个 V2、无 padding、长度精确的网络序控制包（上限 1200 B）。不支持复合包、RTX 或 SDP 协商。见[报文与场景 AC-RTC-14～17](openspec/specs/rtp-sfu-forwarding/spec.md)。

- 当前发布者先发对应 PT 的有效 RTP 绑定 SSRC，再发 SR（200/RC0，28 B），原样扇出给同流订阅端。订阅者只向同流当前发布者发 RR（201/RC1，32 B）、NACK（205/FMT1，16～28 B，1～4 个 PID/BLP，去重前最多 32 个序号）和视频 PLI（206/FMT1，12 B）。目标必须命中相应绑定。
- 每单调秒每端点最多 64、每流最多 128 报，视频 PLI 每流至少间隔 500 ms；超限只计内部诊断。RTCP 不触发 `receiving`、不增加 `rtp_packets`。**原包补发由发布端负责**，补发 RTP 仍计数并扇出，订阅端自行去重。服务端不缓存媒体、不生成报告。
- 先升级到支持 C4.3 RTCP 的本服务，再升级发布/订阅端；旧端仅 RTP 可继续运行，不保证反馈可用。接管应使用新 SSRC，裸 RTCP 不含代次。票据、启动参数与控制 API 不变，明文仅用于可信隔离环境。

**测试工具**：在 Linux 本仓根用 `python3 -I -B tools/rtc_impairment.py --port <回环RTC端口> --seed 43`，客户端仅把 RTC 地址改到输出的 `READY <端口>`。仅绑定/转至 127.0.0.1，最多 8 对来源、1024 个待发包。stdin 每行一条 `mode none`、`mode loss down 5`、`mode jitter down 50`、`mode rate up 800`、`mode drop-video up 1`、`mode outage`、`stats` 或 `quit`；单向模式支持 `up`（客户端发往服务）/`down`，依次按百分比、均匀随机延迟上限 ms、UDP 负载 kbps 或 PT96 包数作用于 RTP。限带排队上限 100 ms，空闲可发一个更慢的单包。短断双向阻断所有报文 1 秒。来源映射保留到进程退出。每次统计同时给出 `sources` 实占数与 `capacity` 上限。十六端点场景只让目标发布端使用代理，其他端点直连。阶段切换丢旧积压，统计见 JSON `previous`/`current`，`forwarded` 只表示内核接受发送。EOF 退出；不改系统网络，生产程序不调用工具。

**验证边界**：[独立与联合记录](openspec/changes/archive/2026-12-26-add-rtc-rtcp-forwarding/tasks.md#验证记录)分开留证。独立测试先用通用 UDP 对端核对反馈路由和撤权，联合回环再由两个 LiveMesh 客户端验证实际补包、调码与持续播放。联合自动化使用合成源、无头渲染和虚拟音频时钟，不代表隔离局域网或设备已测；现场清单由 LiveMesh README 维护，本工具不能注入非回环链路。

```sh
"$SR_BUILD/debug/streamrelay" --rtmp --http-port 8080 \
  --control-port 1985 --control-token ctl-secret --rtc-port 1990
# 为同一流键登记发布与订阅票据后
python3 tools/rtc_peer.py send 'rtc://127.0.0.1:1990/__defaultVhost__/rtc/demo?token=<publish-ticket>'
python3 tools/rtc_peer.py recv 'rtc://127.0.0.1:1990/__defaultVhost__/rtc/demo?token=<listen-ticket>'
```

### 监听地址与流键虚拟主机（vhost）规则

- **监听地址**：默认 `--listen 127.0.0.1` 只监听本机回环。传 `--listen 0.0.0.0` 监听所有本机 IPv4 网卡，传具体网卡 IPv4（如 `192.168.1.20`）则只在该地址监听，`127.0.0.1` 不开放媒体端口。`--listen` 只接受规范 IPv4 字面量（拒绝 `localhost`、IPv6、非四段缩写和重复参数），绑定非本机地址或端口被占用时输出含地址与 `bind` 原因的 `START_FAILED` 并立即非零退出，不残留已绑定的另一监听端口。
- **流键 vhost 归一**：`tcUrl` 或 HTTP `Host` 中的主机为**任意 IP 字面量（IPv4/IPv6）或 `localhost`** 时，统一映射到默认虚拟主机 `__defaultVhost__`；只有非 IP 的域名（如 `example.com`）才作为独立 `vhost`。因此主播向 `rtmp://<网卡IP>:1935/live` 推流、观众向 `http://127.0.0.1:8080/live/demo.flv` 或 `http://<网卡IP>:8080/live/demo.flv` 拉流，命中的都是同一个 `__defaultVhost__/live/demo`。重复 `Host` 头、含空白/控制字符或非法端口的 `Host` 返回 `400 Bad Request`。
- **跨机配合 LiveMesh 部署（无代码改动）**：将 StreamRelay 以 `--listen 0.0.0.0` 启动，把 LiveMesh 的 `--publish-base` / `--play-base`（或 `LIVEMESH_PUBLISH_BASE` / `LIVEMESH_PLAY_BASE`）配成该机器可达地址（例如 `rtmp://192.168.1.20:1935/live` 与 `http://192.168.1.20:8080/live`），LiveMesh 登记的 `__defaultVhost__/live/<live_id>` 票据即可正常命中。本次只在单机 WSL 的非回环网卡地址（`172.20.x.x`）做过回环外接口验证，未做多物理机实测。

### 跨机监听与推流示例

```sh
# 在 IP 为 192.168.1.20 的 Linux 机器上监听所有网卡（无鉴权示例）
"$SR_BUILD/debug/streamrelay" --rtmp --listen 0.0.0.0 --port 1935 --http-port 8080
# 主播推流：rtmp://192.168.1.20:1935/live/demo
# 观众播放：http://192.168.1.20:8080/live/demo.flv 或 http://192.168.1.20:8080/live/demo.m3u8
# 注意：监听 0.0.0.0 且未开媒体鉴权时，同一网络内任何人都能推流/拉流，生产环境请配合控制票据或网络隔离。
```

控制请求头（含末尾空行）最多 8 KiB，正文最多 4 KiB。畸形字段、重复参数或超限请求返回 `400`；已知端点使用错误方法返回 `405`。撤销响应中的 `closed` 是成功投递的关闭任务数，不是已确认断开的连接数。Worker 普通任务队列满时仍会请求独立关闭，需通过对端断开及流状态判断结果。

### 鉴权模式下的 Origin–Edge 回源（`purpose=relay` 与 `--origin-relay-token`）

控制接口登记票据的 `purpose` 支持三种**严格隔离**的用途：

| `purpose` | 凭据位置与适用范围 | 能否跨用途使用 |
| --- | --- | --- |
| `publish` | RTMP `publish` 的 `?token=`（或流名后缀 `?token=`） | 否：不能拉流 |
| `watch` | HTTP-FLV / HLS 播放的 `?token=`（FLV/HLS 与分片 URL 自动带 `?token=`） | 否：不能推流，也不能放在 `X-Relay-Token` 里回源 |
| `relay` | 回源专用请求头 `X-Relay-Token: <票据>`，**仅用于 HTTP-FLV** | 否：不能当 `?token=` 拉 FLV/HLS，不能推流 |

- **Edge 配置**：在 Origin 的回环控制接口为对应流键 `__defaultVhost__/<app>/<stream>`（或域名 `<vhost>/<app>/<stream>`）登记 `purpose=relay` 的票据，然后在 Edge 启动参数中加 `--origin-relay-token <票据>`（或环境变量 `STREAMRELAY_ORIGIN_RELAY_TOKEN`）。Edge 向 Origin 发出的 HTTP-FLV 回源请求会带上 `X-Relay-Token: <票据>`，URL 中不带 `?token=`。
- **角色与参数约束**：`--origin-relay-token` 和 `STREAMRELAY_ORIGIN_RELAY_TOKEN` 只允许用于 Edge；Origin 模式携带会 `START_FAILED` 非零退出。CLI 与环境变量同时提供但值不同时同样报错退出，错误与日志均不打印票据原文。
- **Edge 本地观众鉴权独立**：Edge 自己的 `--control-port` / `--control-token` 用来登记和校验**本地观众**的 `watch` 票据，与 `--origin-relay-token` 互不干扰。四种组合均支持：Origin 鉴权 + Edge 透明分发（Edge 本地不开鉴权）、Origin 与 Edge 都开鉴权（两侧票据各自独立登记）、Origin 不鉴权 + Edge 鉴权、两者都不鉴权。Origin 未开鉴权时忽略 `X-Relay-Token`（与忽略 `?token=` 一致）。
- **请求歧义与 `Host` 规则**：同时携带 `?token=` 和 `X-Relay-Token` 返回 `400 Bad Request`；重复 `X-Relay-Token` 返回 `400`；`X-Relay-Token` 用于 HLS 路径时若没有有效 `watch` 票据则返回 `403`。Edge 回源请求的 `Host` 头：默认流键（`__defaultVhost__`）写 `127.0.0.1:<上游端口>`（不会因 `--origin` 写域名而偏离默认 vhost），自定义域名 `vhost` 写该 `vhost:<上游端口>`，保证 Origin 端解析出的流键与 Edge 请求流键一致。
- **撤销、到期与防打源冷却**：撤销或到期 `relay` 票据只会断开用该票据的活动回源连接（其他 `relay` 票据的回源和 `watch` 观众不受影响）。Origin 明确返回 `401`/`403` 表示凭据被拒绝时，Edge 进入固定 **3 秒冷却窗口**（`deny_cooldown`），期间该流的本地 HTTP-FLV / HLS 新请求立即返回 `503 Service Unavailable`（带完整 HTTP 状态行，已订阅但尚未就绪的观众同样立即收到 `503` 关闭），且**不发起上游重试、不延长冷却时间**；冷却结束且当前无在途拉流后，下一次观众请求才会重新尝试一次回源（所以补登记新票据后最多 3 秒即可自动恢复，无需重启 Edge）。上游 `404`/`504`/网络不可达仍按原有单计时器指数退避加抖动重试。已撤销但未过期的票据按 `GrantStore` 防复活规则不能用同名重新登记，换发新票据时需把 Edge `--origin-relay-token` 更新为新值。
- **安全边界**：默认回源仍是明文 HTTP。显式设置 `--origin-tls --origin-ca <ca.pem>` 后，Edge 使用 OpenSSL TLS 客户端、校验证书链和服务名，并在握手失败时直接终止回源，绝不降级为明文。TLS 模式下 `X-Relay-Token` 由加密连接承载，CA 文件必须由服务用户只读访问。未启用 TLS 时 `X-Relay-Token` 仍是明文 HTTP 头，只适用于可信内网/VPC 或外部加密隧道。`--origin-server-name` 可用于 Origin 地址是 IP 但证书 SAN 使用 DNS 名称的部署。票据是否跨重启保留由 `--grant-state` 决定。

```sh
# 1) Origin 开启鉴权（监听所有网卡以便 Edge 连接）
"$SR_BUILD/debug/streamrelay" --rtmp --listen 0.0.0.0 --port 1935 --http-port 8080 \
  --control-port 1985 --control-token origin-ctl-secret

# 2) 在 Origin 上登记 relay 票据（stream_key 需与实际推流一致）
curl -X POST -H 'X-Control-Token: origin-ctl-secret' \
  --data-urlencode 'token=my-edge-relay-ticket' \
  --data-urlencode 'stream_key=__defaultVhost__/live/demo' \
  --data-urlencode 'purpose=relay' \
  --data-urlencode "expires_at_ms=$(( $(date +%s%3N) + 3600000 ))" \
  http://127.0.0.1:1985/control/v1/grants

# 3) Edge 携带回源票据拉流（本例 Edge 本地同时开启观众 watch 鉴权）
"$SR_BUILD/debug/streamrelay" --role edge --origin 127.0.0.1:8080 --http-port 8081 \
  --origin-relay-token my-edge-relay-ticket \
  --control-port 1986 --control-token edge-ctl-secret
```

### 跨主机 TLS 回源

Origin 的 `--http-port` 提供明文 HTTP。使用 TLS 回源时，在 Origin 主机用 TLS 终止代理接收 Edge 的连接，再转发到本机回环 HTTP 端口。代理需要保留原始 `Host` 与 `X-Relay-Token`，关闭响应缓冲，并从日志中排除票据。控制端口仍限回环访问。

例如，代理在内网地址的 8443 端口提供 SAN 为 `origin.test` 的证书。先在 Origin 登记该流的 `relay` 票据，再通过受保护的环境变量 `STREAMRELAY_ORIGIN_RELAY_TOKEN` 提供给 Edge。以下命令在 Edge 上执行，`ORIGIN_IP` 指向代理所在主机，`CA_PEM` 指向签发该证书的 CA 文件。

```sh
"$SR_BUILD/server/streamrelay" --role edge --origin "${ORIGIN_IP}:8443" \
  --origin-tls --origin-ca "$CA_PEM" --origin-server-name origin.test --http-port 8081
```

双机复测使用独立的临时代理和测试票据。运行方式、计时口径与结果见 [P0 跨主机验证记录](docs/p0-secure-relay-ticket-lifecycle-verification.md#跨主机-tls-补测)。

### 当前部署与验证边界

- RTMP 与 HTTP 媒体端口默认监听 `127.0.0.1`，可通过 `--listen` 绑定本机非回环 IPv4 或 `0.0.0.0`。控制接口始终仅监听 `127.0.0.1`。WSL 非回环网卡已验证推流、拉流与回源。
- 已在两台 Linux 主机的直连内网验证 Edge 经 TLS 代理向鉴权 Origin 回源，覆盖同流 HTTP-FLV 与 HLS、主动断链、自动重连和空闲释放。公网链路、复杂路由和生产代理配置未验证。服务端仍未提供原生 TLS 监听、RTMP 回源或自动续票。
- 鉴权回归结果、逐场景覆盖、历史 LiveMesh 联调证据与验收范围见[媒体鉴权补充验证记录](docs/media-access-control-verification.md)。该变更已于 2026-12-25 验收；验收记录不包含部署或推送授权。
- M3.2 的千级指标来自无鉴权 HTTP-FLV、回环网络和 15–20 秒稳态窗口；TTFF 测量的是收到首个视频 IDR，不是播放器送显。详见[测量口径](docs/m3.2-tuning-report.md#3-负载模型与复现命令)。

## 对端错误与断流行为

| 场景 | 对端实际看到的结果 |
| --- | --- |
| 重复同流键推流 | 第二路收到 `NetStream.Publish.BadName` 并断开，原发布者不受影响 |
| 请求不存在的流（无活跃发布者） | HTTP `404 Not Found` 并关闭连接 |
| 冷流等待超时（发布中但无配置/IDR） | 非阻塞等待最长 5 秒后返回 HTTP `504 Gateway Timeout` 并关闭连接 |
| 非法请求 / 路径穿越 / 超长头 | HTTP `400 Bad Request`（非 GET/OPTIONS 返回 `405 Method Not Allowed`）并关闭连接 |
| CORS 预检 `OPTIONS` | HTTP `204 No Content`（含 `Access-Control-Allow-Origin: *`） |
| 推流正常结束 | 观众收到 HTTP Chunked 终止块 `0\r\n\r\n` 后干净关闭（实测 VLC 触发 `EndReached`，flv.js 触发 `LOADING_COMPLETE`/`ended`） |
| 开启鉴权后无票据/错票据/错用途/错流键/过期票据 | RTMP 收到 `NetStream.Publish.Unauthorized`，HTTP-FLV / HLS 播放列表与分片返回 `403 Forbidden` 并关闭连接 |
| `X-Relay-Token` 与 `?token=` 同时携带，或重复 `X-Relay-Token` / `Host` 头 | HTTP `400 Bad Request` 并关闭连接（不订阅、不触发回源） |
| Edge 回源被 Origin 以 `401`/`403` 拒绝 | Edge 进入 3 秒冷却窗口（不后台重试、不延长冷却），本地 FLV/HLS 请求立即返回 `503 Service Unavailable` 并关闭；冷却结束后自动允许重试一次 |
| 撤销活动票据 | 对应发布或观看连接被关闭；发布撤销释放流键并结束订阅，观看撤销仅影响该票据的连接 |
| 观众停读（慢连接） | 队列超过高水位 `512 KiB` 时保留已部分写出的队头并丢弃待发旧帧，等待队列回落至低水位 `128 KiB` 且新 IDR 到达后自动重发最新 Sequence Header 恢复；超过 `2 MiB` 硬上限、`write-timeout-ms` 或等待 IDR 超 `10 s` 时仅断开该观众并归零内存池占用，发布者与正常观众不受影响 |

### 正常停机与资源上限

收到 SIGINT 或 SIGTERM 后停止接入和读取，只发送已经进入待发队列的内容。标准错误显示 `DRAINING`。所有工作线程共用首次停机起算的 2 秒期限，队列空即提前关闭。到期仍无法发送时报告 `drain_timeout`，放弃余量并正常退出。重复信号不会延长等待。

媒体接入上限为 4096 条，含待交接连接（独立控制接口不占用媒体连接槽位）。每个工作线程待交接连接最多 64 条、跨线程定向出站任务最多 8192 项、连接工作任务最多 32768 项。媒体负载由全局有界分级内存池分配（`2 KiB` / `16 KiB` / `64 KiB` / `256 KiB` 四档，总硬上限 `64 MiB`），HTTP-FLV 多观众通过 `sendmsg` 零拷贝共享只读负载。RTMP 连接输出上限 256 KiB，HTTP-FLV 播放连接慢读高低水位 `128 KiB / 512 KiB`、硬上限 `2 MiB`、IDR 等待上限 `10 s`；HTTP 请求头上限 8 KiB。RTMP 协议层入站 Chunk Size 上限 65536 字节（服务端出站 4096 字节），单条控制/AMF0 消息上限 64 KiB，单条音视频消息上限 2 MiB，AMF0 最大嵌套深度 16，单连接活跃 `csid` 上限 64。

## 本机播放器测试工具

Windows PowerShell 7 中先设置 `$env:CACHE_ROOT = 'E:\Cache'`（或 `. E:\env.ps1`）。运行 `pwsh -NoProfile -File tools/prepare_players.ps1` 将校验后的 VLC、flv.js 准备到 `Packages/StreamRelay/players`；`python tools/m15_assets.py` 在 `Packages/StreamRelay/m15` 生成测试音。`obs_control.mjs setup` 默认从该处读取素材。VLC、flv.js 探针默认输出到 `TestResults/StreamRelay/m15`，专用浏览器目录在 `Temp/StreamRelay/chrome-m15`，均相对于缓存根。这些工具不参与服务端构建。

## 准备单元测试环境

在 Linux 运行 `bash tools/prepare_googletest.sh`。脚本首次通过 curl 下载 GoogleTest 1.17.0 源码，用 SHA-256 核对后本地编译，安装到 `$CACHE_ROOT/Packages/StreamRelay/googletest-1.17.0/`。再次运行复用已校验的压缩包。无需安装到系统目录。该步骤需要 Bash、curl、tar、sha256sum、CMake 和 C++17 工具链。

预设通过 `GTest_ROOT` 提供安装位置。CTest 注册 `network_tests`（M1.1 底层网络与回显桩回归）、`rtmp_tests`（M1.2 RTMP 协议与并发单元测试）、`media_tests`（M1.3 H.264/AAC 解包、GOP 缓存与中途订阅测试）、`flv_tests`（M1.4 FLV 封装、HTTP 解析与非阻塞冷流等待测试）、`pool_slow_reader_tests`（M2.1 有界内存池、分散写零拷贝与慢观众 GOP 跳帧恢复测试）、`hls_tests`（M2.2 Annex B/ADTS、188 字节 TS/CRC32/PCR、滑动 M3U8 与统一路由测试）、`edge_relay_tests`（M3.1 HTTP-FLV 客户端解封装、并发请求合并、退避抖动、宽限期重入、HLS 租约与旧代次隔离测试）、`access_control_tests`（票据校验、撤销、过期与控制接口单元测试）、`process_lifecycle`、`access_process_lifecycle`、`listen_address_lifecycle` 和 `auth_relay_process_lifecycle`（Python 黑盒进程测试，可分别通过 `python3 tests/process_test.py "$SR_BUILD/debug/streamrelay" -v`、`python3 tests/access_process_test.py "$SR_BUILD/debug/streamrelay" -v`、`python3 tests/listen_address_test.py "$SR_BUILD/debug/streamrelay" -v` 与 `python3 tests/auth_relay_process_test.py "$SR_BUILD/debug/streamrelay" -v` 单独执行）。

RTC 回归包括 `rtc_tests` 的 RTP/RTCP 与会话单测、`rtc_process_lifecycle` 的真实 UDP 进程测试和 `rtc_impairment` 的回环工具测试。可用 `ctest --preset debug -R '^(RtpPacketTest\.|RtcpPacketTest\.|RtcServerTest\.|rtc_process_lifecycle$|rtc_impairment$)' --no-tests=error --output-on-failure` 单独运行，不需要启动 LiveMesh。[独立与联合记录](openspec/changes/archive/2026-12-26-add-rtc-rtcp-forwarding/tasks.md)分别列出。

## 目录与能力

| 模块 | 当前职责或计划 |
| --- | --- |
| `src/main.cpp`、`src/net/` | 启动参数（Origin/Edge）、信号、单/双监听主从 Reactor、非阻塞连接、`sendmsg` 分散写队列、跨线程代次安全投递与限时停机 |
| `src/access/` | 可选媒体鉴权票据存储、连接登记、主动断流与回环控制接口 |
| `src/rtc/` | 可选 UDP 端点登记、发布接管、空闲清理与同流键 RTP 原样转发；测试对端见 `tools/rtc_peer.py` |
| `src/protocol/rtmp/` | 已实现简单握手、Chunk/扩展时间戳、AMF0、推流信令、规范化流键与单发布者互斥 |
| `src/media/` | 已实现统一只读 MediaPacket、有界分级内存池、H.264/AAC 解包、有界 GOP 缓存、热流中途订阅、非阻塞冷流等待与慢读高低水位/GOP 跳帧恢复 |
| `src/protocol/flv/` | 已实现 HTTP/1.1 Chunked 封装与客户端解封装、零拷贝 FLV Tag/PreviousTagSize 分散写、统一 HTTP 播放路由与慢读恢复/硬上限隔离 |
| `src/protocol/hls/` | 已实现手写 Annex B/ADTS、188 字节 MPEG-TS（PAT/PMT/CRC32/PES/PCR）、内存切片与滑动 M3U8 |
| `src/cluster/` | 已实现 Origin/Edge 按需回源状态机、并发请求合并、退避抖动、宽限期重入、HLS 租约续期与旧代次隔离 |
| `tools/` | 独立 C++17 `epoll` 压测工具（`streamrelay_loadtest`）、M3.2 编排与 `/proc` 采样脚本（`run_m32_bench.py`）、M1.5 实机探针与 GoogleTest 准备脚本 |

## 容量压测与调优（M3.2）

构建 Release 服务端与独立压测工具后，可一键复现单流 1,000 路、10 流分散、5% 慢读混合及 Origin-Edge 1,000 路回源四组场景（完整环境、瓶颈与优化前后对比见 [M3.2 调优报告](docs/m3.2-tuning-report.md)）：

```sh
cmake -S . -B "$SR_BUILD/server" -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build "$SR_BUILD/server" --parallel 4
mkdir -p "$CACHE_ROOT/TestResults/StreamRelay"
python3 tools/run_m32_bench.py \
  --server "$SR_BUILD/server/streamrelay" \
  --loadtest "$SR_BUILD/server/streamrelay_loadtest" \
  --workers 4 --viewers 1000 --bitrate-kbps 1000 --connect-rate 250 --duration-sec 20 \
  --json-out "$CACHE_ROOT/TestResults/StreamRelay/m32_optimized.json"
```
