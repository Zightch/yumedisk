# Gateway-Storer TLS 待办

## 1. 文档定位

本文档记录当前阶段 `gateway <-> storer` TLS、gateway 配置文件和 storer 配置文件的收口方案。

本方案以 [开发原则](../development/development-principles.md) 为正式约束，只完成当前唯一需要的闭环：

```text
storer
  -> plaintext Hello
  -> TLS（按 gateway 配置决定是否要求 mTLS）
  -> framed transport
  -> StorerRegister
  -> gateway-storer business protocol
```

连接方向保持不变：

```text
storer ----主动连接----> gateway
```

gateway 是 TLS server，`role=storer` 的 storer 是 TLS client。`role=whole` 不经过外部 gateway-storer 网络链路。

## 2. 实现前基线

当前 gateway-storer 顺序为：

```text
TCP
  -> plaintext HelloRequest
  -> plaintext HelloResponse(empty capabilities)
  -> plaintext framed transport
  -> StorerRegister
```

当前实现中：

- storer 主动连接 `storer.gateway_addr`。
- gateway 在 `storer.listen_addr` 接受连接。
- `gateway_token` 在 `StorerRegister` 中发送，用于 route trust。
- gateway client-facing 和 `role=whole` 已支持 `Hello -> TLS -> transport`。
- client-facing 证书和私钥暂时由 `--tls-cert`、`--tls-key` 传入。
- server 配置文件位于可执行文件同目录的 `config.toml`，与 `~/.yumedisk` 无关。

本阶段完成后的唯一正式顺序为：

```text
TCP
  -> plaintext HelloRequest
  -> plaintext HelloResponse(tls: true\r\n)
  -> TLS handshake
  -> framed transport
  -> StorerRegister
```

## 3. 与开发原则的对应关系

### 3.1 极简核心

- gateway-storer 正式链路只保留 TLS，不增加产品级明文模式。
- gateway 的 `[client]` 与 `[storer]` 分别配置服务端证书和私钥，两个 listener 的部署身份互不绑定。
- 只有 gateway `[storer]` 和 storer `role=storer` 支持 `tls_ca_file_paths`；client-facing 链路没有 CA 配置能力。
- storer 验证 gateway 时使用系统 CA 加显式配置 CA，不增加跳过校验或 server name 覆盖。
- 不做 TLS 热加载、证书轮换、0-RTT、ALPN 等当前没有真实落点的能力。

### 3.2 激进更新与删除优先

- 新版 gateway 不保留 storer-facing 明文兼容开关。
- storer 不增加 `require_tls`；连接到未声明 TLS 的 gateway 直接失败。
- 配置收口后直接删除 `--tls-cert`、`--tls-key`，不保留命令行覆盖配置的双轨入口。
- 删除只返回“TLS required”错误的旧构造函数壳，正式构造入口直接接收收口后的配置。
- 明文只允许存在于协议单元测试的明确测试边界，不能形成产品 runtime 模式。

### 3.3 单一真实来源

- gateway client-facing TLS material 只来自 `[client]`，storer-facing TLS material 只来自 `[storer]`。
- storer 的 whole TLS material 只来自 `[whole]`，outbound TLS material 只来自 `[storer]`。
- `gateway_token` 继续只承担应用层 route trust，不复制为 TLS 状态。
- TLS connection 只由 transport 持有，不在 bootstrap、watchdog 和业务层各保存一份连接状态。

### 3.4 边界闸口

- 配置加载边界集中校验字段组合、文件存在性、PEM 和证书密钥匹配。
- Hello/capabilities 边界集中处理严格 UTF-8、语法和 TLS capability。
- TLS handshake 边界集中完成 CA、有效期和 endpoint identity 校验。
- register gate 只处理 TLS 已成立后的 route 注册，不重复判断 TLS。

### 3.5 结构与依赖

- bootstrap 负责 `Hello -> TLS` 切层，不承载 register 或数据面语义。
- transport 只接收已经升级完成的 `net.Conn`，不感知证书路径和 capability。
- gateway/storer runtime 只编排配置、bootstrap、transport 和业务 handler。
- Go 包依赖继续保持单向下沉，不为 TLS 增加反向依赖或中转壳。

### 3.6 测试与文档

- 覆盖非法输入、握手失败、资源释放、注册后断线和重连窗口，不只验证 happy path。
- TLS 落地时同步更新正式协议和 server 实现文档，删除“gateway-storer 仍为明文”的旧口径。
- 本 todo 完成后不作为第二套正式事实源；正式行为以 `docs/protocols` 和 `docs/projects/server` 为准。

## 4. 范围

### 4.1 本阶段包含

- gateway storer-facing Hello 声明 `tls: true`。
- gateway storer listener 在 Hello 后完成 TLS server handshake。
- storer outbound connection 严格解析 capabilities 并完成 TLS client handshake。
- storer 使用系统 CA 和 `gateway_addr` 的 host 验证 gateway 证书。
- TLS 后复用现有 transport、register、heartbeat、重连、session 和数据面。
- gateway 两个 listener 与 storer 两种角色的 TLS 文件路径统一进入各自语义分组。
- gateway-storer 支持由 gateway 配置开启 mTLS，并支持为该链路追加可信 CA。
- 移除 client-facing TLS 的 `--tls-cert`、`--tls-key`。
- 清理本轮配置收口后失去意义的旧构造入口。
- 本地自动化测试和 `vm_win11` 远程端到端验证。
- 使用 `vm_win11-admin` 上的 Npcap/dumpcap 抓取 loopback gateway-storer 链路。

### 4.2 本阶段不包含

- storer-facing 明文兼容模式或 `require_tls`。
- client-facing mTLS 或 client-facing CA 配置。
- 证书固定、跳过证书验证或 server name 覆盖。
- TLS session resumption、0-RTT、ALPN。
- 证书自动签发、轮换或热加载。
- gateway token 轮换。
- 多 gateway、route 副本或故障迁移。
- 修改 client-facing network-core TLS 行为。
- 修改 `~/.yumedisk` 或 UI 配置。

## 5. TLS 行为

### 5.1 gateway

gateway storer-facing Hello 成功响应固定包含：

```text
tls: true\r\n
```

要求：

- 复用现有严格 UTF-8 capabilities 编码规则。
- Hello 响应完整写出后才开始 TLS server handshake。
- handshake 完成后才创建 transport runtime 和 register gate。
- handshake 使用独立 bootstrap timeout。
- 非 TLS 字节跟在 capability 后面时直接断开。
- 最低 TLS 1.2，同时允许 TLS 1.3。
- `[storer].tls_ca_file_paths` 为空时使用 `tls.NoClientCert`。
- `[storer].tls_ca_file_paths` 非空时使用配置 CA 构建 `ClientCAs`，并启用 `tls.RequireAndVerifyClientCert`。
- `[client]` 固定使用 `tls.NoClientCert`，没有 CA 配置能力。
- TLS 配置错误时在开始监听前启动失败，不能形成半启动状态。

### 5.2 storer

storer 收到 HelloResponse 后：

1. 严格解析 UTF-8 capabilities。
2. 要求存在精确的 `tls: true`。
3. 使用系统 CA、配置追加 CA 和 endpoint identity 验证 gateway。
4. 配置了 storer client cert/key 时，将其作为客户端身份参与 gateway 要求的 mTLS。
5. handshake 成功后才启动 transport 并发送 `StorerRegister`。

固定失败行为：

| 情况 | 行为 |
| --- | --- |
| 未声明 `tls` | bootstrap fatal |
| capability 非法 | bootstrap fatal |
| 系统 CA 与追加 CA 均不信任 | bootstrap fatal |
| 证书过期或尚未生效 | bootstrap fatal |
| DNS/IP SAN 不匹配 | bootstrap fatal |
| gateway 要求 mTLS 但 storer 没有有效客户端证书 | bootstrap fatal |
| TLS handshake 失败或超时 | bootstrap fatal |

不存在失败后尝试明文 register 的路径。

### 5.3 endpoint identity

名称校验只使用 `storer.gateway_addr` 的 host：

- host 是域名时发送对应 SNI，并校验 DNS SAN。
- host 是 IP 时校验 IP SAN。
- 端口不参与名称校验。
- 不通过反向 DNS、监听地址或证书内容猜测替代名称。

### 5.4 Go `tls.Config` 字段归属

Go 使用同一个 `tls.Config` 类型配置客户端和服务端，但字段按握手角色生效：

| 字段 | 生效角色 | 本项目用途 |
| --- | --- | --- |
| `Certificates` | 客户端和服务端 | 服务端提供 server cert；storer 在 gateway 请求客户端证书时提供 client cert |
| `RootCAs` | 客户端 | storer 验证 gateway 服务端证书 |
| `ServerName` | 客户端 | storer 校验 gateway DNS/IP identity，并在域名场景发送 SNI |
| `ClientAuth` | 服务端 | gateway storer-facing listener 决定是否要求并验证 storer 客户端证书 |
| `ClientCAs` | 服务端 | gateway 验证 storer 客户端证书的 CA 池 |

固定约束：

- `ClientAuth` 是服务端策略，不写入 storer outbound 的 `tls.Client` 配置。
- `ClientCAs` 只属于 gateway storer-facing server config，不写入任何客户端配置。
- `RootCAs` 只属于 storer outbound client config，不写入 gateway 或 whole 的 server config。
- `Certificates` 在两侧含义不同：server config 中是服务端身份，client config 中是可选客户端身份。
- client config 的 `RootCAs=nil` 虽然会让 Go 隐式使用系统根证书，但本项目需要追加配置 CA，因此显式调用 `x509.SystemCertPool()`、追加配置 CA，再赋给 `RootCAs`。
- server config 不加载系统 CA。gateway 启用 mTLS 时，`ClientCAs` 只包含 `[storer].tls_ca_file_paths` 明确配置的 CA。

### 5.5 四类 TLS config

gateway client-facing server config：

```go
&tls.Config{
	MinVersion:   tls.VersionTLS12,
	Certificates: []tls.Certificate{clientFacingServerCertificate},
	ClientAuth:   tls.NoClientCert,
}
```

该配置不设置 `RootCAs` 或 `ClientCAs`。

gateway storer-facing server config 默认是：

```go
config := &tls.Config{
	MinVersion:   tls.VersionTLS12,
	Certificates: []tls.Certificate{storerFacingServerCertificate},
	ClientAuth:   tls.NoClientCert,
}
```

只有 `[storer].tls_ca_file_paths` 非空时才增加：

```go
config.ClientAuth = tls.RequireAndVerifyClientCert
config.ClientCAs = configuredClientCAPool
```

其中 `configuredClientCAPool` 从 `x509.NewCertPool()` 开始，只加载配置文件列出的 CA，不调用 `x509.SystemCertPool()`。

storer `role=whole` client-facing server config：

```go
&tls.Config{
	MinVersion:   tls.VersionTLS12,
	Certificates: []tls.Certificate{wholeServerCertificate},
	ClientAuth:   tls.NoClientCert,
}
```

该配置同样不设置 `RootCAs` 或 `ClientCAs`。

storer `role=storer` outbound client config：

```go
config := &tls.Config{
	MinVersion: tls.VersionTLS12,
	ServerName: gatewayHost,
	RootCAs:    systemAndConfiguredCAPool,
}
if clientCertificateConfigured {
	config.Certificates = []tls.Certificate{storerClientCertificate}
}
```

其中 `systemAndConfiguredCAPool` 固定按以下顺序产生：

```text
x509.SystemCertPool()
  -> 严格追加 [storer].tls_ca_file_paths
  -> 赋给 tls.Config.RootCAs
```

客户端证书放在 `Certificates` 后，只有 gateway 请求客户端证书时才会被用于握手。storer outbound config 不设置 `ClientAuth` 或 `ClientCAs`。

### 5.6 CA 文件加载

- gateway server client-CA pool 从空池开始，只加载显式配置 CA。
- storer client root-CA pool 从系统池开始，再加载显式配置 CA。
- `x509.SystemCertPool()` 失败时 storer 启动失败，不能退化成只有自定义 CA 或空 CA 池。
- `tls_ca_file_paths` 中每个文件必须存在、可读，并至少包含一张合法 CA certificate。
- 任一 PEM block 损坏、不是 certificate、certificate 解析失败或不满足 CA 用途时，整个配置加载失败，不能因为同一文件里还有一张合法证书就静默接受。
- 所有 CA 与 cert/key 都在 runtime 启动、监听或拨号 worker 启动前完成加载；握手路径不重复读配置文件。
- 构造完成并交给 `tls.Server` 或 `tls.Client` 后不再修改该 `tls.Config` 及其证书池。

### 5.7 frp 参考实现

实现时参考桌面 frp 项目中的字段分工，但不照搬其可选策略：

- `frps/internal/control/runtime/listener/tls/tls.go`：server config 使用 `Certificates`，mTLS 时使用 `RequireAndVerifyClientCert + ClientCAs`。
- `frpc/internal/client/backend_tls.go`：client config 使用 `RootCAs + ServerName`，mTLS 时把客户端身份放入 `Certificates`。
- frp 允许监听侧选择是否加载系统 CA；YumeDisk gateway 不提供该开关，服务端 client-CA pool 固定只加载配置 CA。
- frp 允许客户端选择是否加载系统 CA；YumeDisk storer 不提供该开关，客户端 root-CA pool 固定为系统 CA 加配置 CA。

## 6. 配置文件收口

### 6.1 字段命名

证书和私钥路径统一为：

```text
tls_cert_file_path
tls_key_file_path
tls_ca_file_paths
```

不使用 `tls_cert_file`、`tls_key_file`、`tls_cert` 或 `tls_key`，字段语义与现有 `storage_file_path` 保持一致。

### 6.2 gateway 配置

gateway 的两个 listener 分别配置 TLS identity，只有 storer-facing listener 支持客户端 CA：

```toml
[client]
listen_addr = "0.0.0.0:9736"
tls_cert_file_path = "certs/client-server.pem"
tls_key_file_path = "certs/client-server.key"

[storer]
listen_addr = "0.0.0.0:9836"
gateway_token = "..."
tls_cert_file_path = "certs/storer-server.pem"
tls_key_file_path = "certs/storer-server.key"
tls_ca_file_paths = [
  "certs/storer-client-root-ca.pem",
]
```

固定语义：

- `[client].tls_cert_file_path` 与 `[client].tls_key_file_path` 只服务 client-facing listener。
- `[client]` 不允许 `tls_ca_file_paths`，固定 `tls.NoClientCert`。
- `[storer].tls_cert_file_path` 与 `[storer].tls_key_file_path` 只服务 storer-facing listener。
- `[storer].tls_ca_file_paths` 为空或省略时使用 `tls.NoClientCert`。
- `[storer].tls_ca_file_paths` 非空时只使用这些显式 CA 构建 `ClientCAs`，并启用 `tls.RequireAndVerifyClientCert`；gateway 不把系统 CA 混入客户端证书信任池。
- 两组证书路径允许由部署者显式指向相同文件，但配置层不隐式共用或回退。

### 6.3 storer 配置

`role=whole` 的 TLS identity 只配置在 `[whole]`：

```toml
role = "whole"
storage_file_path = "data/disk.img"
claim_code_rw = "..."

[whole]
listen_addr = "0.0.0.0:9736"
tls_cert_file_path = "certs/whole-server.pem"
tls_key_file_path = "certs/whole-server.key"
```

`role=storer` 的 outbound TLS 配置只存在于 `[storer]`：

```toml
role = "storer"
storage_file_path = "data/disk.img"
claim_code_rw = "..."

[storer]
gateway_addr = "gateway.example.com:9836"
gateway_token = "..."
tls_cert_file_path = "certs/storer-client.pem"
tls_key_file_path = "certs/storer-client.key"
tls_ca_file_paths = [
  "certs/private-gateway-root-ca.pem",
]
```

角色校验规则：

- `role=whole` 必须同时配置 `[whole].tls_cert_file_path` 和 `[whole].tls_key_file_path`。
- `[whole]` 不允许 `tls_ca_file_paths`，client-facing listener 固定 `tls.NoClientCert`。
- `role=storer` 必须要求 gateway 声明 TLS。
- `[storer].tls_cert_file_path` 和 `[storer].tls_key_file_path` 必须同时存在或同时省略；同时存在时作为 mTLS 客户端身份。
- storer 启动时先取得 `x509.SystemCertPool()`，再把 `[storer].tls_ca_file_paths` 中的证书严格追加到该池。
- `[storer].tls_ca_file_paths` 为空时仍使用系统 CA，不代表跳过服务端验证。
- 不增加 `require_tls`、证书验证跳过或 server name 覆盖字段。
- `[network].compression_enabled` 保持原有数据面含义，不承载 TLS 配置。

### 6.4 路径语义

- 绝对路径直接使用。
- TLS 相对路径相对于 `config.toml` 所在目录解析。
- 保存配置时保留用户填写的原始路径，不强制写成机器相关的绝对路径。
- 错误信息输出字段名、配置文件路径和解析后的目标路径。
- 本轮不顺带改变 `storage_file_path` 的既有解析语义，避免扩大任务范围。

### 6.5 配置校验闸口

进程启动顺序固定为：

```text
load config
  -> validate field combinations
  -> resolve TLS paths
  -> load and validate certificate/key
  -> construct runtimes
  -> open all listeners / outbound workers
```

缺少字段、文件不可读、PEM 非法或证书密钥不匹配时直接启动失败。不能等某条连接到来后再发现静态 TLS 配置错误。

### 6.6 删除旧入口

配置收口完成后：

- 删除 gateway/storer 的 `--tls-cert`、`--tls-key`。
- 不保留命令行优先级或兼容别名。
- 删除只返回 TLS-required 错误的 `NewRuntime` / `NewWholeRuntime` 旧壳。
- 正式 runtime 构造入口收成一个，不保留 `WithClientTLS` 作为长期中转名。
- 测试如需注入证书，使用明确的测试 fixture 或底层构造边界，不建立产品级 plaintext runtime。
- 旧配置缺少必需字段时明确报错，不自动猜测或写回证书路径。

## 7. 连接与故障边界

### 7.1 连接所有权

- Hello 阶段只由 bootstrap owner 读写连接。
- TLS handshake 阶段只由 TLS bootstrap owner 读写连接。
- handshake 完成后才把升级后的 `net.Conn` 交给 transport。
- register、watchdog 和 transport 不能提前并发读取连接。
- TLS connection 关闭必须唤醒 pending RPC、heartbeat 和 transport loop。
- urgent/normal 调度继续只在完整 frame 边界切换。

### 7.2 fatal 与重连

- TCP dial 失败：沿用既有重连循环。
- Hello/TLS/register bootstrap 失败：沿用 bootstrap fatal 进程退出口径。
- 注册成功后的 TLS 连接断开：按 route 失效收束并进入既有重连循环。
- 每次重连重新执行 TCP、Hello、TLS、register，不复用失效 TLS 状态。
- rw/ro route connection 各自拥有独立连接和重连状态机。

错误链保留具体技术原因；顶层可继续使用当前“疑似不是正常的 gateway，进程已退出”的用户提示。

## 8. 实施顺序

### 阶段 A：配置 schema 收口

- 增加 gateway `[client]`、gateway `[storer]`、storer `[whole]` 和 storer `[storer]` 的条件 TLS 字段。
- 增加 `tls_ca_file_paths` 数组的严格解析、保存与角色/分组校验。
- 增加角色条件校验和 TLS 相对路径解析。
- 更新配置初始化、加载、保存和测试。
- 分别从各语义分组构造 client-facing server、storer-facing server、whole server 或 storer outbound TLS runtime。

### 阶段 B：删除旧配置与构造入口

- client-facing TLS 切换为 `config.toml`。
- 删除 `--tls-cert`、`--tls-key`。
- 收束 runtime 正式构造函数并删除错误壳、过渡入口和失效测试。
- 保持 `~/.yumedisk` 完全不变。

### 阶段 C：gateway storer-facing TLS

- storer-facing Hello 返回 `tls: true`。
- Hello 后执行 TLS server handshake。
- 根据 `[storer].tls_ca_file_paths` 在 `NoClientCert` 与 `RequireAndVerifyClientCert` 之间做唯一决策。
- handshake 成功后才进入 register gate 和 transport。
- 增加非法 TLS、超时和连接清理测试。

### 阶段 D：storer outbound TLS

- 严格解析 capabilities 并强制 TLS。
- 使用 Go 系统 CA 池、配置追加 CA 和 endpoint identity 完成 TLS client handshake。
- 配置 cert/key 时向要求 mTLS 的 gateway 提供客户端证书。
- 保持 rw/ro 独立连接、watchdog 和重连结构。

### 阶段 E：正式文档与自动化回归

- 更新 gateway-storer 协议顺序和 server 当前实现文档。
- 删除 gateway-storer 明文正式口径。
- 运行 server 全量测试。
- 验证 client-facing TLS 配置迁移、whole、route 注册、心跳、重连、session 和数据面。

### 阶段 F：`vm_win11` 远程验收

- 构建并分发 gateway、storer、rust-cli。
- gateway、storer、rust-cli 使用普通 `vm_win11` 终端运行。
- 仅 dumpcap/Npcap 使用 `vm_win11-admin`。
- 完成双段 TLS 的端到端挂载与数据面验证。
- 抓取 loopback storer-facing 端口，确认 Hello、TLS、encrypted application data 顺序。

## 9. 自动化测试清单

### 配置边界

- gateway 两个 listener 分别加载各自的 `tls_cert_file_path`、`tls_key_file_path`。
- gateway `[client]` 出现 `tls_ca_file_paths` 时配置失败。
- gateway `[storer]` CA 为空时为 `NoClientCert`，非空时为 `RequireAndVerifyClientCert`。
- `role=whole` 缺任一 `[whole]` TLS path 时失败，出现 CA 字段时失败。
- `role=storer` 的 cert/key 只出现一个时失败。
- `tls_ca_file_paths` 数组、空数组和多文件 round-trip 正常。
- 相对 TLS path 按配置文件目录解析。
- 任一文件不存在、PEM 非法、证书密钥不匹配或 CA 文件不含有效证书时启动失败。
- 旧命令行 TLS 参数和旧构造壳已删除。

### Bootstrap 与 TLS

- gateway storer-facing Hello 返回 `tls: true`。
- handshake 成功后才能读取第一帧 `StorerRegister`。
- storer 拒绝空 capability、非法 UTF-8、非法语法和未知 `tls` 值。
- 系统 CA 与追加 CA 均不信任、有效期错误、DNS/IP SAN 不匹配时失败。
- gateway 配置 CA 后拒绝无证书、不受信任或用途错误的 storer 客户端证书。
- gateway 未配置 CA 时不要求 storer 客户端证书。
- TLS 失败后不发送明文 `StorerRegister`。
- handshake timeout 确定性关闭连接和 goroutine。

### 生命周期与数据面

- TLS 下 register、heartbeat、open、describe、read、write 正常。
- close/data-changed notice 正常桥接。
- urgent/normal 调度保持 frame boundary。
- 注册后断线能撤销 route/grant/session 并进入重连。
- rw/ro 分别建立 TLS connection，单条失败不污染另一条状态。

## 10. `vm_win11` 联调

环境约束以 [联调环境说明](../development/joint-debugging-environment.md) 为准。

拓扑：

```text
vm_win11
  test.staticplant.top -> 127.0.0.1

  rust-cli
    -> test.staticplant.top:9736
    -> client-facing TLS
    -> gateway

  storer
    -> test.staticplant.top:9836
    -> gateway-storer TLS
    -> gateway
```

证书和私钥位于：

```text
C:\Users\0\Desktop\test.staticplant.top
```

执行前只读确认具体文件名、SAN、有效期和系统信任状态。联调可以让 gateway 两组路径显式指向同一组证书，但实现必须分别从 `[client]` 和 `[storer]` 读取。

storer 必须使用：

```toml
gateway_addr = "test.staticplant.top:9836"
```

不能改成 `127.0.0.1:9836` 后仍期待仅含域名 SAN 的证书通过验证。

抓包由 `vm_win11-admin` 在 VM 内运行：

```powershell
dumpcap.exe `
  -i \Device\NPF_Loopback `
  -f "tcp port 9836" `
  -w C:\Users\0\Desktop\storer-tls-loopback.pcapng
```

抓包至少证明：

```text
plaintext HelloRequest
  -> plaintext HelloResponse(tls: true\r\n)
  -> TLS ClientHello
  -> TLS ServerHello
  -> encrypted application data
```

功能日志和 rust-cli 端到端读写用于证明加密 application data 内承载 register、heartbeat 和业务帧。

## 11. 远程验收用例

VM 大联调使用三个独立端口并抓取完整 loopback 流量：

| 链路 | 端口 | 服务端身份 | 客户端信任/身份 | 预期 |
| --- | --- | --- | --- | --- |
| client -> gateway | `9736` | 系统信任的 `test.staticplant.top` | rustls 系统 CA | Hello、单向 TLS、业务读写成功 |
| gateway -> storer | `9836` | 私有 CA 签发的 `test.staticplant.top` | storer 系统 CA + 私有 CA；按用例提供 client cert | 单向 TLS 与 mTLS 均成功 |
| client -> whole | `9936` | 系统信任的 `test.staticplant.top` | rustls 系统 CA | Hello、单向 TLS、业务读写成功 |

一次完整抓包覆盖 `tcp port 9736 or tcp port 9836 or tcp port 9936`，并分别保存过滤后的三条链路证据。自签材料由本机 OpenSSL 产生在仓库忽略的 `tmp` 目录，通过 `http://192.168.86.1/` 上传 VM，不进入 Git。

故障矩阵：

| 用例 | 变更 | 预期边界 |
| --- | --- | --- |
| client-facing 不可信服务端 | gateway/whole 改用未加入 Windows 系统池的自签证书 | rust client 在 TLS 校验失败，无业务帧 |
| gateway-storer 名称不匹配 | storer 用 `127.0.0.1:9836` 连接仅含 DNS SAN 的证书 | storer bootstrap fatal，不发送明文 register |
| gateway-storer 不可信服务端 | 不向 storer 的 `tls_ca_file_paths` 添加私有 CA | storer bootstrap fatal |
| mTLS 缺客户端身份 | gateway 配置 client CA，storer 不配置 cert/key | gateway 在 TLS 阶段拒绝 |
| mTLS 客户端身份不受信任 | storer 使用另一私有 CA 签发的 client cert | gateway 在 TLS 阶段拒绝 |
| mTLS 正确身份 | gateway 配置 client CA，storer 使用对应 ClientAuth cert/key | TLS、register、数据面成功 |

### 用例 1：完整双段 TLS

rust-cli 通过 client-facing TLS 连接 gateway，gateway 通过 gateway-storer TLS 转发到 storer，完成 auth、open、describe、read、write/readback、heartbeat 和 close。

### 用例 2：gateway 未声明 TLS

storer 直接 bootstrap fatal，不发送 `StorerRegister`，不尝试明文兼容。

### 用例 3：名称校验失败

使用 `127.0.0.1:9836` 连接只包含 `test.staticplant.top` SAN 的证书，TLS 失败且不发送明文 register。

### 用例 4：不可信证书

gateway 临时使用系统不信任证书，storer 验证失败；项目不提供跳过验证开关。

### 用例 5：注册后断线重连

TLS register 成功后断开 route，确认 route/session 收束；gateway 恢复后 storer 重新完成 TCP、Hello、TLS、register。

### 用例 6：gateway-storer mTLS

gateway `[storer]` 配置 client CA，storer `[storer]` 配置由该 CA 签发且具备 ClientAuth 用途的 cert/key，确认 mTLS、register 和数据面成功；随后分别验证无客户端证书和不受信任客户端证书均在 TLS 阶段失败。

## 12. 完成标准

### 2026-07-12 验收记录

本轮已在 `vm_win11` 完成实现验收：

- rust-cli 使用 Windows 系统 CA 成功挂载 `test.staticplant.top:9736` 的 gateway 路由盘和 `test.staticplant.top:9936` 的 whole 盘，两者均完成 Auth、Open、Describe，状态为 `online=true`。
- gateway-storer 使用本机 OpenSSL 生成的 DNS-only 服务端证书和私有 CA：mTLS 正确客户端身份注册成功；gateway 清空 client CA、storer 清空 client cert/key 后，单向 TLS 注册同样成功。
- mTLS 缺客户端证书时 gateway 报 `client didn't provide a certificate`；使用 rogue CA 签发身份时，客户端证书选择因 issuer 不匹配而不发送，gateway 同样在 TLS 阶段拒绝。
- storer 改用 `127.0.0.1:9836` 连接 DNS-only 证书时报 `doesn't contain any IP SANs`。
- storer 去掉追加私有 CA 后报 `certificate signed by unknown authority`。
- gateway client-facing 改用未加入 Windows 系统池的私有证书后，rustls 报 `UnknownIssuer`；显式设置 `require_tls=false` 仍然报同一 TLS 校验错误，确认 server 声明 TLS 时不会降级。
- Go 全量测试 `go test ./... -count=1 -timeout=120s` 通过，包含 TLS 下 register、heartbeat、session 和数据面读写集成测试。

Npcap loopback 完整抓包：

```text
C:\Users\0\Desktop\storer-tls-joint\captures\all-three-links.pcapng
SHA256 8ed34e848ec61b7cab872b4c830d8b1d38a2bae0ec52eef5366405e0d93a0ce3
2611 packets, 288992 bytes
```

分链路文件：

```text
client-gateway.pcapng   82888 bytes
gateway-storer.pcapng  117448 bytes
client-whole.pcapng    89416 bytes
```

包级统计：

| 端口 | Hello magic | `tls: true` | ClientHello | ServerHello |
| --- | ---: | ---: | ---: | ---: |
| `9736` | 6 | 3 | 3 | 3 |
| `9836` | 14 | 7 | 7 | 7 |
| `9936` | 2 | 1 | 1 | 1 |

gateway-storer 首条成功 stream 的顺序为：12-byte HelloRequest、12-byte HelloResponse header、11-byte `tls: true\r\n`、TLS ClientHello（SNI `test.staticplant.top`）、TLS 1.3 ServerHello、加密 Application Data。全包搜索 `joint-gateway-token` 的明文帧数为 `0`。

### 完成项

- gateway-storer 只有 `Hello -> TLS -> transport -> StorerRegister` 一条正式路径。
- storer 使用系统 CA、配置追加 CA 和 endpoint identity 验证 gateway。
- TLS 失败不存在明文降级或产品级兼容开关。
- `gateway_token` 只在 TLS 建立后的 register 中发送。
- gateway 两个 listener 的 TLS identity 分别只来自 `[client]` 与 `[storer]`。
- client-facing gateway 和 whole 没有 CA 配置能力，固定 `NoClientCert`。
- gateway `[storer]` 通过 CA 数组在单向 TLS 与 mTLS 之间做明确决策。
- storer `role=storer` 可提供客户端证书。
- 路径字段统一为 `tls_cert_file_path`、`tls_key_file_path`。
- CA 路径数组统一为 `tls_ca_file_paths`。
- `--tls-cert`、`--tls-key` 和失效构造壳被删除。
- 现有 register、heartbeat、重连、session、notice 和数据面测试通过。
- 正式文档与当前实现一致，不保留 gateway-storer 明文旧口径。
- `~/.yumedisk` 无任何变化。
- `vm_win11` 端到端验证和 loopback 抓包通过。

## 13. 后续工作

只有出现明确需求后才另立任务讨论：

- 证书自动轮换或热加载。
- gateway token 轮换。
- 多 gateway 和 route 高可用。
- server 配置管理 UI。
