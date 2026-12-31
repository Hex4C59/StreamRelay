# Spec Delta

## ADDED Requirements

### Requirement: TLS 保护 Origin–Edge HTTP-FLV 回源

当 Edge 显式启用 TLS 回源时，Edge SHALL 在发送 HTTP 请求和回源票据前完成 TLS 握手与服务端身份校验，并在握手成功后继续使用现有 HTTP-FLV、流键和 Singleflight 契约。

#### Scenario: AC-TLS-01 有效证书下完成鉴权回源
- **GIVEN** Origin 使用受信任证书监听 TLS 回源端口，Edge 配置正确的 CA、服务名和 `relay` 票据，目标流已有配置与 IDR
- **WHEN** 多个观众同时从 Edge 请求同一流的 HTTP-FLV 或 HLS
- **THEN** Edge 先完成 TLS 握手，再发送带 `X-Relay-Token` 的 HTTP-FLV 回源请求，所有观众收到可解码媒体
- **AND** 同一流仍只建立一条上游连接，Origin 侧只看到一次有效回源票据校验

### Requirement: TLS 身份校验失败时拒绝回源

Edge SHALL 校验证书链、有效期和服务名。CA 不可用、证书过期、证书链不受信或服务名不匹配时，Edge MUST 拒绝本次回源并返回不泄露凭据的明确错误。

#### Scenario: AC-TLS-02 证书校验失败不输出媒体
- **GIVEN** Edge 启用 TLS，Origin 分别提供不受信 CA、过期证书或与配置服务名不匹配的证书
- **WHEN** 观众请求对应流的 HTTP-FLV 或 HLS
- **THEN** Edge 不发送 HTTP 请求或 `X-Relay-Token`，本地观众得到 `503 Service Unavailable` 或既有回源失败语义
- **AND** 日志只记录脱敏的 TLS 错误类别，不包含票据、控制令牌或完整请求内容

### Requirement: TLS 配置错误和握手失败禁止明文降级

显式启用 TLS 后，配置加载失败、握手失败或对端中止握手 MUST 结束本次回源，不得自动切换到明文 HTTP，也不得把 TLS 失败伪装成成功的 Origin–Edge 会话。

#### Scenario: AC-TLS-03 TLS 失败不触发明文回源
- **GIVEN** Edge 显式启用 TLS，Origin 仅开放明文 HTTP 或在 TLS 握手阶段主动关闭连接
- **WHEN** 观众请求该流并在失败期间重复建立新连接
- **THEN** Edge 的上游连接尝试全部停留在 TLS 失败路径，不出现明文 HTTP 回源请求
- **AND** 既有 `401`/`403` 回源拒绝冷却与其他网络失败退避语义保持可区分，冷却或退避不得通过明文重试绕过

#### Scenario: AC-TLS-04 TLS 配置错误快速失败
- **GIVEN** 启动参数或环境配置指定不存在、不可读或格式错误的 CA、证书或私钥文件
- **WHEN** 启动 Edge
- **THEN** 服务以非零状态输出 `START_FAILED` 或等价的明确配置错误，不输出 `READY`，不监听可接收观众请求的媒体端口
- **AND** 错误输出不包含私钥内容、票据原文或控制令牌

### Requirement: 回源票据只在加密通道中传输

启用 TLS 回源时，`relay` 票据 MUST 只出现在已建立的加密会话内，日志、启动输出、错误响应和明文探针数据不得包含票据原文。

#### Scenario: AC-TLS-05 传输与日志均不泄露回源票据
- **GIVEN** Edge 使用有效 TLS 配置和票据 `R` 建立回源
- **WHEN** 通过回环抓包、测试传输层和标准输出/标准错误检查回源过程
- **THEN** 抓包中只能观察到 TLS 密文，无法在明文 HTTP 字节中找到 `R`
- **AND** Edge、Origin 和测试进程日志均不包含 `R` 的原文

### Requirement: 未启用 TLS 时保持显式的兼容模式

未启用 TLS 的 Edge SHALL 保留现有可信内网明文 HTTP 回源行为。服务必须能从配置或启动输出明确判断当前回源模式，不得在 TLS 配置缺失时声称已加密。

#### Scenario: AC-TLS-06 明文兼容模式不改变现有回源契约
- **GIVEN** Edge 未配置 TLS，Origin 仅提供现有明文 HTTP-FLV 回源端口
- **WHEN** 多个观众请求同一流并经历宽限期重入与释放
- **THEN** Edge 按现有 Singleflight、旧代次隔离、HLS 租约和宽限期契约完成播放与回源释放
- **AND** 启动输出或诊断状态明确标识未启用 TLS，文档说明该模式只适用于受信任网络
