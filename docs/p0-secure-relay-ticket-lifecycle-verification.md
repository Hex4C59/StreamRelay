# P0 TLS 与票据生命周期验证记录

[`add-secure-relay-ticket-lifecycle`](../openspec/changes/archive/2026-12-30-add-secure-relay-ticket-lifecycle/) 已于 2026-12-30 验收并归档。原验收时尚未执行的任务 5.4 在归档后完成[双机 TLS 补测](#跨主机-tls-补测)，开发者于同日单独确认验收通过。

## 已实现范围

- Edge 使用 `--origin-tls --origin-ca` 时通过 OpenSSL 3.x 建立非阻塞 TLS 回源，校验证书链、服务名和有效期，握手失败不会降级为明文。
- TLS 回源在握手完成前不发送 HTTP 请求或 `X-Relay-Token`，明文 Origin 探针只收到 TLS ClientHello。
- `GrantStore` 可选使用 `--grant-state`。状态文件采用版本头、字段边界和 SHA-256 完整性校验，文件权限要求为 `0600`，不保存票据原文。
- 登记、续期、撤销和到期清扫通过临时文件、`fsync`、原子替换和父目录刷新提交。撤销和到期关闭回调在授权锁外投递。
- 新增 `POST /control/v1/grants/renew`。续期仅延长仍有效票据的期限，保持流键、用途和分组，成功响应不回显票据。

## 归档时的自动化结果

在 Ubuntu-24.04 WSL、OpenSSL 3.x、C++17 下执行，构建输出位于 `E:\Cache\Build\StreamRelay`：

| 验证项 | 命令 | 结果 |
| --- | --- | --- |
| OpenSpec 严格校验 | `openspec validate add-secure-relay-ticket-lifecycle --strict` | 通过 |
| Debug 全量 | `ctest --preset debug` | 120/120 通过 |
| ASan/UBSan P0 核心 | `ctest --preset asan-ubsan -R "HttpFlvUpstreamTlsTest\|AccessControlTest\|AccessEndpointTest\|EdgeRelayTest\|grant_state_process_lifecycle\|tls_relay_process_lifecycle"` | 34/34 通过 |
| TSan P0 核心 | `TSAN_OPTIONS=halt_on_error=1 ctest --preset tsan -R "AccessControlTest\|AccessEndpointTest\|EdgeRelayTest"` | 30/30 通过 |
| TSan 进程回归 | `TSAN_OPTIONS=halt_on_error=1 ctest --preset tsan -R "tls_relay_process_lifecycle\|grant_state_process_lifecycle"` | 2/2 通过 |
| TLS 双进程 | `PYTHONPATH=tests python3 tests/tls_relay_process_test.py <streamrelay>` | 通过 |
| 票据重启进程 | `python3 tests/grant_state_process_test.py <streamrelay>` | 通过 |

TLS 进程场景覆盖有效 CA/SAN、错误 SAN、明文 Origin、HTTP-FLV 媒体响应、回源票据头和日志脱敏。票据进程场景覆盖五种用途登记、状态重启、续期、撤销、损坏文件、进程终止窗口和摘要文件检查。

## 跨主机 TLS 补测

2026-12-30，任务 5.4 在两台 x86-64 Ubuntu 20.04.6 Linux 主机上通过。两机交换过 Origin 与 Edge 角色。最终脚本两轮共 4 个角色进程均返回 0。版本为 `640acb3` 加本地 P0 工作区及下述套接字修复。两侧运行相同的 Release 程序，SHA-256 为 `35cf2149bf0f14d84cc9a14610dea3d0fc1ba423a8ff077d6fb56e8f15d2f288`。

### 链路与负载

- 两端 `ip -4 route get <对端 IPv4>` 分别选中 A 的 `ens85f0` 和 B 的 `ens3f1`，同一私网直连，无下一跳网关。测试代理校验连接来源为指定对端 IP。SSH 只用于传包、发起测试与读取结果，传包转发在测试前已关闭。
- Origin 侧用回环 RTMP 推送仓库样本 [hls_scene_a_sample.flv](../tests/fixtures/hls_scene_a_sample.flv)，按时间戳循环发送 H.264/AAC。用回环控制接口登记随机 `publish` 和 `relay` 票据。Python 3.8.10 临时代理使用系统 OpenSSL 1.1.1f 终止 TLS，转发到同机 StreamRelay Origin 的回环 HTTP 端口。
- Edge 通过 IP 连接代理，按 `origin.test` 校验 DNS SAN，SNI 为 `origin.test`。两方向的初次回源和重连都协商到 TLS 1.3、`TLS_AES_256_GCM_SHA384`。代理收到唯一的 `X-Relay-Token` 头，转发到真实 Origin 校验。独立的测试控制连接也使用 TLS，负责交付临时票据和传递断链指令，不计入媒体回源数。
- Edge 本地同时保持 3 个 HTTP-FLV 观众，再获取同流 HLS 列表和分片。HLS 租约 10 秒，`--origin-grace-ms 500`。在租约有效时主动关闭第一条 TLS 回源，等 Edge 自行重连后再接入一个新观众。

### 最终两轮观测

| 指标 | A 为 Origin、B 为 Edge | B 为 Origin、A 为 Edge |
| --- | --- | --- |
| 3 个观众首个完整 IDR（毫秒） | 11.16 / 11.17 / 11.25 | 10.34 / 9.76 / 9.83 |
| 首次回源 HTTP 字节 / 持续秒数 | 123725 / 5.0104 | 88776 / 5.0109 |
| 首次回源应用吞吐（kbit/s） | 197.55 | 141.73 |
| 各 FLV 观众约 5 秒吞吐（kbit/s） | 188.22 / 182.30 / 182.30 | 126.35 / 126.35 / 126.35 |
| HLS 分片 | 47564 字节，253 个 TS 包 | 47564 字节，253 个 TS 包 |
| 断链至新上游首批 HTTP 响应（毫秒） | 311.64 | 311.26 |
| 重连后新观众首个完整 IDR（毫秒） | 0.87 | 0.70 |
| Origin 订阅者采样 | 0 → 1 → 1 → 1 → 0 | 0 → 1 → 1 → 1 → 0 |
| Edge 启动 / 空闲释放后的套接字数 | 1 / 1 | 1 / 1 |

首帧从观众发起连接计到取得完整 AVC 配置及首个 IDR，并与样本逐字节核对。恢复时间在代理端用单调时钟测量，从发起断链到再次向 Edge 发出已鉴权的 HTTP 200 首批数据。两个指标均不含播放器解码与显示时间。回源吞吐按代理向 TLS 写入的 HTTP 字节数乘 8 除以持续秒数及 1000 计算，包含响应头与起播缓存，排除 TLS 和 TCP 封装。各观众吞吐从首帧齐备后开始采样。短窗口包含的 GOP 不同，数据仅描述本轮负载，不能据此推断链路带宽或容量上限。

### 按场景核对

| 场景 | 两个方向分别观察到的结果 |
| --- | --- |
| AC-TLS-01、AC-03 | 并发观众共用 1 条回源。断链前、断链后各 1 次有效 HTTP 拉流，无并行重复建连。HLS 列表可读，逐包校验 188 字节对齐和同步字节。 |
| AC-04、AC-06、AC-07 | 3 个旧连接均收到完整 Chunked 结束块和 EOF，未残留半个 HTTP 块或 FLV 标签。HLS 租约触发自动重试。停止访问后上游连接和 Origin 订阅者均归零。 |
| AC-TLS-02 | 错误服务名 `mismatch.test`、无关 CA、过期证书各触发 5 次握手失败。未向 Origin 发出 HTTP 请求。每个场景观众均在冷流等待超时后收到 504。 |
| AC-TLS-03、AC-TLS-05 | 明文探针收到 5 次 TLS 握手尝试，未观察到明文 GET 或回源票据。观众收到 504。两侧服务日志未发现测试票据原文。 |
| AC-15 | 未登记的回源票据经 TLS 到达 Origin 后得到 1 次 403。Edge 连续 2 次本地请求均返回 503，冷却期未再次打源。 |

### 调试和回归

1. 本轮先给 [TLS 进程测试](../tests/tls_relay_process_test.py) 增加 `/proc/<pid>/fd` 套接字基线检查。修复前执行 `ctest --preset debug -R '^tls_relay_process_lifecycle$' --output-on-failure` 失败，正常播放结束后剩 2 个套接字，预期 1 个。[OpenSSL 3.0.13 的 SSL_set_fd 实现](https://github.com/openssl/openssl/blob/openssl-3.0.13/ssl/ssl_lib.c#L1314-L1324) 对套接字使用 `BIO_NOCLOSE`。现由回源会话独立持有套接字和 TLS 对象，先释放 TLS 再关闭描述符。进程测试也改为检查 Edge 的实际标准输出和标准错误。
2. 前两轮用共享文件触发故障，先后观察到旧连接缺少结束标记、等待断链超时。改用独立 TLS 控制连接确认指令顺序，保留结束块断言并增加 EOF 和未消费字节检查。相同服务程序随后正反向各通过 2 轮。早期异常未再出现，未单独确定首轮异常根因。
3. 扩展证书测试时，同名异钥的测试 CA 引发 `TLSV1_ALERT_DECRYPT_ERROR`。改用独立签发者名称后，代理分别观察到未知 CA 和证书过期告警。上表只取最终脚本的第 6、7 轮。第 1、2、5 轮失败均未计入通过结果。
4. 在 Ubuntu 24.04 WSL 依次执行下列命令。Debug、Release、ASan/UBSan、TSan 的 CTest 均为 120/120。核对了 `streamrelay_cluster` 的 Sanitizer 编译参数，未见 Sanitizer 报告。四套预设又各自单跑 `tls_relay_process_lifecycle`，均为 1/1。独立 Release 和静态测试版均通过 TLS 进程测试。

```sh
export CACHE_ROOT=/mnt/e/Cache
export SR_BUILD="$CACHE_ROOT/Build/StreamRelay"
for p in debug release asan-ubsan tsan; do
    cmake --preset "$p" && cmake --build --preset "$p" --parallel 6 || exit 1
    TSAN_OPTIONS=halt_on_error=1 ctest --preset "$p" --output-on-failure || exit 1
    TSAN_OPTIONS=halt_on_error=1 ctest --preset "$p" -R '^tls_relay_process_lifecycle$' || exit 1
done
cmake -S . -B "$SR_BUILD/server" -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build "$SR_BUILD/server" --parallel 4
python3 tests/tls_relay_process_test.py "$SR_BUILD/server/streamrelay"
```

### 双机复现

两台测试机系统库均低于项目要求的 OpenSSL 3.0。此次在 WSL 用 OpenSSL 3.0.13 静态库单独编译测试程序，未更改主机依赖。静态链接器提示 `dlopen`、`getaddrinfo`、`gethostbyname` 可能要求同版本 glibc，测试用 IP 直连。可在具备项目依赖的两端直接使用同一份可运行的 Release 二进制。

```sh
BUILD="$SR_BUILD/tls-20261230-csTlxClm"
cmake -S . -B "$BUILD" -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release \
    -DOPENSSL_USE_STATIC_LIBS=TRUE -DCMAKE_EXE_LINKER_FLAGS='-static -s'
cmake --build "$BUILD" --target streamrelay --parallel 6
python3 tests/tls_relay_process_test.py "$BUILD/streamrelay"
sha256sum "$BUILD/streamrelay" tests/cross_host_tls_test.py
```

[双机脚本](../tests/cross_host_tls_test.py) 需手动启动，常规 CTest 不访问内网。两端使用相同的 `tests/` 脚本及样本、可读的 `/proc`、Python 3.8+ 和 OpenSSL CLI。两端同一用户共享一个新的空目录 `RUN`，权限为 `0700`。允许 Edge 访问 Origin 指定内网 IP 的两个临时 TCP 端口。分别设置 `SR_BIN` 为服务程序路径，`ORIGIN_IP` 与 `EDGE_IP` 为两台机器的内网 IPv4。在 Origin 创建目录并先启动，45 秒内在 Edge 启动另一端。

```sh
# Origin 端。SHARED_ROOT 为当前用户的共享目录，Edge 使用相同的 RUN 值。
RUN=$(mktemp -d "$SHARED_ROOT/streamrelay-test.XXXXXXXX")
printf '%s\n' "$RUN"
timeout -k 5s 130s python3 -B tests/cross_host_tls_test.py "$SR_BIN" origin "$RUN" "$ORIGIN_IP" "$EDGE_IP"

# Edge 端
timeout -k 5s 95s python3 -B tests/cross_host_tls_test.py "$SR_BIN" edge "$RUN" "$ORIGIN_IP" "$EDGE_IP"
```

两端均须返回 0 并输出对应的 JSON。交换角色时另建空目录并对调 IP。最终脚本仅在共享目录中放置临时 CA 公钥证书、端口、二进制摘要与一次性协调信息，私钥保留在生成端。实测后两侧进程、证书、协调目录、临时程序和传输转发均已清理。脱敏结果留在本机 `$CACHE_ROOT/TestResults/StreamRelay/tls-20261230-csTlxClm/cross-host.json`。

## 未验证项与边界

- 仅验证两台内网 Linux 主机之间的 Edge 到 TLS 代理链路。未验证公网、生产证书部署、DNS 解析、多网卡路由、长时间容量、抓包审计、播放器送显或 LiveMesh 联调。Origin 的 HTTP 监听器仍为明文。
- 未引入客户端证书、动态证书热更新或分布式票据存储。TLS CA 或状态文件变化需要重启服务。
- WSL 与 Windows 文件时间存在时钟偏差，构建日志出现 `Clock skew detected` 警告，未观察到编译或测试失败。

在 PowerShell 中执行 `.\.agents\node_modules\.bin\openspec.cmd validate --all --strict`，OpenSpec 2.4.1 校验 12/12 通过。`list --json` 显示没有活动变更。任务 5.4 的[补测验收记录](../openspec/changes/archive/2026-12-30-add-secure-relay-ticket-lifecycle/tasks.md#归档后补测2026-12-30)保留原归档时间和范围，现行规格未因补测变更。
