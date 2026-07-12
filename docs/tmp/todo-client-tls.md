# Client TLS 待办

## 1. 文档定位

本文档记录当前阶段 `client -> server` TLS 的设计边界、实施顺序和联调验收口径。

本阶段只解决以下链路：

```text
network-core client
  -> Hello
  -> TLS
  -> framed transport
  -> client-facing business protocol
```

这里的 server 包含：

- `whole` 角色对 client 暴露的入口
- `gateway` 的 client-facing 入口

本文档命名为 `client-tls`，是因为当前工作只收口 client-facing TLS。虽然 `gateway -> storer` 同样属于后续 TLS 工作，但不在本阶段解决。

## 2. 当前事实

当前网络顺序为：

```text
TCP
  -> HelloRequest
  -> HelloResponse
  -> framed transport
```

现有 `HelloResponse.server_capabilities` 为空。协议已经把 TLS 预留在 `Hello` 与 framed transport 之间，但实现尚未切层。

network-core 当前直接把完成 Hello 的 `TcpStream` 交给 transport。transport 内部由独立读写线程共享 TCP stream；接入 TLS 后不能假设 TLS stream 也能按同样方式安全拆分。

现有 `NetworkRuntimeConfig` 主要服务于 session 数据面配置。TLS 决策发生在认证和 session 建立之前，因此 `require_tls` 必须属于连接级 network runtime，而不是磁盘、session 或持久化配置。

## 3. 开发原则

本阶段以 [开发原则](../development/development-principles.md) 为正式约束，并遵守以下具体口径：

- 不修改 `~/.yumedisk` 下的内容、格式、读取逻辑或初始化流程。
- TLS 配置只存在于 network runtime，连接建立时读取一次。
- 默认安全：network-core 的 `require_tls` 默认是 `true`。
- 禁止隐式降级：Hello 已声明 TLS 时，TLS 握手失败不得回退明文。
- 保持协议分层：Hello 负责 bootstrap，TLS 负责安全通道，transport 只负责帧边界。
- 不把证书、私钥、CA 或 TLS 状态放入业务帧。
- 客户端固定使用 Windows 系统 CA 池，不引入项目私有 CA 配置。
- 当前只做单向 TLS，不请求客户端证书，不做双向认证。
- 优先收清最小闭环，不为 gateway-storer TLS 提前增加抽象和配置。
- 保持现有同步运行时风格，不为 TLS 单独引入 async runtime。

其中 `require_tls=false` 是当前明确需要的 network runtime 行为，不是为假设中的未来版本预留扩展点。正式 server 仍只有 TLS 主路径；该开关只改变客户端在对端没有声明 TLS 时是否允许继续。

## 4. 明确范围

### 4.1 本阶段包含

- 定义并实现 Hello capabilities 的 UTF-8 文本格式。
- server 在 client-facing Hello 响应中声明 `tls: true`。
- `whole` client listener 在 Hello 后完成 TLS server handshake。
- `gateway` client listener 在 Hello 后完成 TLS server handshake。
- network-core 解析 capabilities，并在 transport 前完成 TLS client handshake。
- network-core 增加连接级 `require_tls`，默认开启。
- `rust-cli nc` 增加 `require_tls=<true|false>` 运行时开关。
- TLS 后继续复用现有 framed transport 和业务协议。
- 使用 `vm_win11` 做最终纯远程联调。

### 4.2 本阶段不包含

- `gateway -> storer` TLS。
- 修改 gateway-storer Hello 行为。
- storer 出站 TLS client。
- gateway storer listener 的 TLS server handshake。
- 双向 TLS 或客户端证书。
- 自定义客户端 CA、证书固定或跳过证书验证。
- `~/.yumedisk` 持久化配置变更。
- UI 配置入口。
- TLS session resumption、0-RTT、ALPN 或应用层多协议协商。
- TLS 内部性能优化。

gateway-storer 在本阶段继续保持现有明文顺序：

```text
TCP -> Hello -> framed transport -> StorerRegister
```

不得因为 client-facing Hello 增加 TLS，就让共享的 bootstrap helper 自动改变 gateway-storer 行为。

## 5. Hello capabilities

client-facing server 成功响应的 payload 暂定为：

```text
tls: true\r\n
```

编码和解析规则：

- 整个 payload 必须是合法 UTF-8。
- 每行采用 `key: value\r\n`。
- key 使用小写 ASCII，建议限制为 `[a-z][a-z0-9-]*`。
- 不允许空 key、重复 key、NUL 或其他非法控制字符。
- 当前 `tls` 只接受精确值 `true`。
- 未识别但语法合法的 key 由当前实现忽略，为后续能力扩展保留空间。
- 非法 UTF-8 或非法语法属于 bootstrap 失败，直接关闭连接，不进入 TLS 或 transport。
- body 已由 Hello header 携带长度，不依赖额外空行作为结束标记。

本阶段不能在通用 `bootstrap.AcceptClient` 中无条件写入 `tls: true`。client-facing profile 才声明 TLS；gateway-storer profile 仍返回当前能力内容并直接进入 transport。

## 6. TLS 行为

### 6.1 Server

client-facing server 固定启用 TLS。运行时只接收服务端证书和私钥，不接收客户端 CA：

```text
server certificate
server private key
```

要求：

- server runtime 启动时加载证书和私钥。
- 缺少文件、文件不可读、证书和密钥不匹配或格式非法时，runtime 启动失败。
- 不能因 TLS 配置错误自动退回明文。
- `ClientAuth` 使用 `NoClientCert`。
- TLS 最低版本暂定为 TLS 1.2，同时允许 TLS 1.3。
- TLS handshake 必须有明确超时，并属于 bootstrap 阶段。
- handshake 完成后才把升级后的连接交给 watchdog、transport 和业务层。

证书和密钥路径只通过 server runtime 构造参数传入。本阶段不规定其持久化来源，也不修改现有 server 配置文件。

### 6.2 network-core

network-core 固定使用 Windows 系统 CA 池验证服务端证书：

- 验证证书链和有效期。
- 使用连接 endpoint 中的主机名执行名称校验。
- endpoint 是 IP 时，证书必须包含对应 IP SAN。
- 不提供 `accept_invalid_certs`、跳过名称检查或自定义 CA 开关。
- 不发送客户端证书。

对于本次联调，客户端必须使用：

```text
test.staticplant.top:<port>
```

不能把连接地址改写为 `127.0.0.1:<port>` 后仍期待域名证书通过名称校验。联调前必须在 `vm_win11` 上确认 `test.staticplant.top` 解析到预期的 `127.0.0.1`，并确认对应证书链在该 VM 的系统证书库中受信任。

### 6.3 require_tls

连接级配置：

```rust
pub struct NetworkConnectionConfig {
    pub require_tls: bool,
}
```

默认值：

```text
require_tls=true
```

决策矩阵：

| Hello capabilities | `require_tls` | 行为 |
| --- | --- | --- |
| 包含 `tls: true` | `true` | 执行 TLS handshake |
| 包含 `tls: true` | `false` | 仍执行 TLS handshake |
| 不包含 `tls` | `true` | 返回 `tls-required` 并关闭连接 |
| 不包含 `tls` | `false` | 允许直接进入明文 transport |
| 非法 UTF-8 或非法语法 | 任意值 | bootstrap 失败并关闭连接 |
| TLS handshake 或证书验证失败 | 任意值 | 关闭连接，不回退明文 |

`require_tls=false` 只用于兼容尚未支持 TLS 的服务端或明确的明文测试环境。它不代表忽略服务端的 TLS 指令。

## 7. network-core 结构调整

### 7.1 配置归属

`require_tls` 必须在建立 `GatewayConnection` 前可用。现有 session 级配置是在连接、认证之后才传入，不能决定 TLS handshake。

计划增加独立的连接级配置，并由连接池在创建连接时传给 `GatewayConnection`。一条已建立并被复用的连接不能动态切换 TLS 策略。

如果相同 endpoint 已存在连接，而新的调用使用不同 `require_tls`，实现必须采用明确策略。当前建议把连接安全配置纳入连接池身份；不能让一个允许明文的既有连接被默认强制 TLS 的调用静默复用。

### 7.2 TLS stream 与 transport

当前 transport 的 TCP 读写线程模型不能直接假定适用于 TLS stream。计划让单一 I/O owner 持有 TLS 状态和底层 socket：

```text
business send
  -> urgent / normal queues
  -> TLS I/O owner
  -> socket

socket
  -> TLS I/O owner
  -> inbound channel
  -> business receive
```

需要保持：

- `send_payload` / `recv_payload` 的上层语义不变。
- urgent 只能在完整 frame 之间抢占下一帧。
- 当前 frame 的 2 字节长度头和 payload 必须完整写完。
- 连接关闭时能唤醒阻塞的发送者和接收者。
- TLS close/error 只触发一次连接断开收尾。
- TLS handshake 尚未完成时不能启动 transport 读写循环。

## 8. rust-cli `nc` 行为

当前命令为：

```text
nc [compress=<true|false>]
```

计划扩展为：

```text
nc [compress=<true|false>] [require_tls=<true|false>]
```

示例：

```text
nc
nc require_tls=true
nc require_tls=false
nc compress=true require_tls=true
```

要求：

- `nc` 无参数时显示当前 network runtime 配置。
- 默认显示 `require_tls=true`。
- 修改只影响后续新建的 network connection。
- 不把配置写入磁盘。
- 不允许把一条已经建立的明文连接原地升级为 TLS。
- 如果修改了连接安全策略，后续连接获取不能继续复用策略不一致的旧连接。
- 输出中明确显示 `require_tls=true|false`，便于远程联调取证。

`compress` 属于 session/data-plane 行为，`require_tls` 属于 connection/bootstrap 行为。两者可以暂时共用 `nc` 命令入口，但实现中不应因此把生命周期不同的配置强行合并为同一个内部对象。

## 9. 实施顺序

### 阶段 A：能力格式

- 增加 Go 和 Rust capabilities 编解码器。
- 增加合法 UTF-8、非法 UTF-8、重复 key、控制字符和未知 key 测试。
- 给 bootstrap 增加显式 client-facing profile，避免影响 gateway-storer。

### 阶段 B：Server client-facing TLS

- 为 `whole` 和 gateway client listener 注入 server TLS runtime 配置。
- 启动时加载证书和密钥。
- Hello 响应写出 `tls: true` 后执行 TLS handshake。
- handshake 成功后才启动 watchdog 和 transport。
- 保持 gateway storer listener 与 storer outbound 完全不变。

### 阶段 C：network-core TLS

- 增加连接级 `NetworkConnectionConfig`。
- 默认 `require_tls=true`。
- 使用 Windows 系统 CA 和 endpoint 主机名验证服务端。
- 完成 TLS I/O owner 与 transport 队列改造。
- 增加 TLS 错误映射、超时和连接关闭收尾。

### 阶段 D：rust-cli

- 扩展 `nc` 参数解析、帮助和稳定输出。
- 明确配置只影响未来新连接。
- 增加命令解析、默认值、非法参数和连接池策略测试。

### 阶段 E：本地自动化验证

- Go 单元测试和 client-facing 集成测试。
- network-core 单元测试和 TLS loopback 测试。
- rust-cli 测试。
- 验证 gateway-storer 既有测试仍按明文通过。

### 阶段 F：`vm_win11` 纯远程验证

- 本机只负责构建和分发产物。
- server 与 `rust-cli` 都复制到 `vm_win11` 桌面侧目录并在 VM 内运行。
- 不使用“本机 server + VM client”的混合验证代替最终验收。
- 首轮优先使用 `whole server + rust-cli`，避免把 gateway-storer 链路混入 client TLS 验收。

## 10. `vm_win11` 联调方案

联调环境事实和工具约束以 [联调环境说明](../development/joint-debugging-environment.md) 为准。

### 10.1 拓扑

首轮固定拓扑：

```text
vm_win11
  test.staticplant.top -> 127.0.0.1

  rust-cli
    -> Hello
    -> TLS with system CA validation
    -> whole server
```

该拓扑虽然网络回环发生在 VM 内，但构建产物的部署、server 启动、客户端启动和验证全部通过远程 VM 完成，因此作为本阶段的纯远程功能验收。

如后续补做 gateway 形态：

```text
rust-cli
  -> client TLS
  -> gateway
  -> plaintext gateway-storer
  -> storer
```

这里必须明确记录 gateway-storer 仍为明文，不能把整条链描述为全链路 TLS。

### 10.2 产物分发

- 在本机仓库构建 server 和 `rust-cli`。
- 优先使用 `http://192.168.86.1/` 向 `vm_win11` 分发。
- VM 侧目标目录使用 `C:\Users\0\Desktop` 下的独立测试目录。
- server 和 `rust-cli` 使用交互终端启动，持续保留日志。
- 不依赖 VM 共享本机工作区。
- 联调结束后只关闭明确的测试终端和测试进程，不清理 MCP runner 或 HTTP 分发进程。

服务端证书和私钥已经位于 `vm_win11` 的以下目录：

```text
C:\Users\0\Desktop\test.staticplant.top
```

本阶段不在文档中猜测目录内的具体文件名；执行联调前先只读确认准确路径，再作为 runtime 参数传给 server。

### 10.3 联调前检查

在 `vm_win11` 上确认：

- `test.staticplant.top` 解析为预期的 `127.0.0.1`。
- 目标端口未被旧 server 占用。
- 证书和私钥文件存在且可读。
- 证书 SAN 包含 `test.staticplant.top`。
- 证书链在 Windows 系统 CA 池下受信任且仍在有效期内。
- 新分发的 server 和 `rust-cli` 版本确实是本轮构建产物。

不能只通过浏览器“看起来可信”代替 network-core 的真实握手验证。

### 10.4 验收用例

#### 用例 1：默认强制 TLS

```text
nc
```

确认输出包含：

```text
require_tls=true
```

随后使用 `test.staticplant.top:<port>` 执行认证和挂载，确认 Hello、TLS、transport、auth、session 与数据面完整成功。

#### 用例 2：显式强制 TLS

```text
nc require_tls=true
```

重新建立连接并完成挂载，结果应与默认行为一致。

#### 用例 3：关闭强制但 server 声明 TLS

```text
nc require_tls=false
```

连接到当前 TLS server。因为 Hello 包含 `tls: true`，客户端仍必须执行 TLS，并成功完成挂载。

#### 用例 4：名称校验

使用 `127.0.0.1:<port>` 连接仅包含 `test.staticplant.top` SAN 的证书时，握手应失败；不能回退明文。

如果证书同时包含 IP SAN，则该用例不适用，应以实际证书 SAN 为准记录结果。

#### 用例 5：不可信或错误证书

用测试证书启动临时 server，客户端应在系统 CA 验证处失败并关闭连接。该用例不能通过增加跳过验证开关实现。

#### 用例 6：明文兼容

使用明确的旧版或测试明文 server：

- `require_tls=true` 时应报 `tls-required`。
- `require_tls=false` 时应允许进入明文 transport。

明文兼容用例不应复用正式 TLS server 进程。

#### 用例 7：基础数据面回归

TLS 挂载成功后至少完成：

- auth
- session open / describe
- 一次读取
- 一次允许条件下的写入与读回
- 正常卸载或 session close
- heartbeat 持续通过

TLS 成功但 transport、心跳或数据面不能稳定运行，不算本阶段完成。

## 11. 自动化测试清单

### Go

- client-facing Hello 返回 `tls: true`。
- TLS handshake 成功后才能读到第一帧 transport payload。
- 非 TLS 字节跟在 Hello 后面时连接失败。
- 证书和密钥加载失败时 runtime 启动失败。
- handshake timeout 能关闭连接。
- gateway-storer Hello 和 transport 回归测试保持明文行为。

### network-core

- capabilities 严格 UTF-8 解码。
- `require_tls` 默认开启。
- 决策矩阵全部覆盖。
- 系统不信任证书时失败。
- 主机名不匹配时失败。
- TLS 失败后不发送明文 transport frame。
- TLS 下全双工 request/response/notice 正常。
- TLS 下 urgent/normal 队列仍只在 frame 边界调度。
- 关闭连接能结束 TLS I/O owner 并唤醒等待者。

### rust-cli

- `nc` 无参数显示配置。
- 接受 `require_tls=true|false`。
- 可与 `compress` 同时设置。
- 拒绝非法布尔值、重复参数和未知参数。
- 配置不写入磁盘。
- 新连接使用新策略，既有连接不会被静默改变安全模式。

## 12. 完成标准

只有同时满足以下条件，本阶段才算完成：

- `whole` 和 gateway client-facing 入口能够在 Hello 后完成单向 TLS。
- network-core 默认强制 TLS，并使用 Windows 系统 CA 验证服务端。
- `rust-cli nc` 可以在运行时切换 `require_tls`，且不产生持久化写入。
- TLS 失败没有明文回退路径。
- gateway-storer 行为未被改变，相关回归测试通过。
- 本地自动化测试通过。
- server 与 `rust-cli` 均部署到 `vm_win11`。
- 使用 `test.staticplant.top` 和 VM 系统信任证书完成纯远程真实挂载与基础数据面验证。
- 测试日志能够证明 Hello、TLS handshake、transport 和业务协议按顺序完成。

## 13. 后续工作

以下内容另立任务，不并入本阶段：

- gateway-storer TLS。
- storer 侧 TLS client 的系统 CA 与服务器名称校验。
- gateway storer listener 的证书配置。
- 双向 TLS。
- TLS 配置持久化和 UI。
- 跨主机 TLS 抓包与密钥日志分析。

## 14. 2026-07-12 实施与联调记录

本轮已经完成：

- Go/Rust Hello capabilities 严格 UTF-8 编解码与测试。
- gateway/whole client-facing 单向 TLS，证书与私钥只通过进程参数注入。
- network-core `rustls + rustls-native-certs` 系统 CA、名称校验、默认 `require_tls=true` 与禁止降级。
- TLS/明文共用单一 I/O owner 的 framed transport。
- rust-cli `nc require_tls=<true|false>` 和按安全策略隔离的连接池。
- server、network-core、rust-cli 全量测试以及 tauri-client 编译回归。

`vm_win11` 纯远程验证结果：

- `test.staticplant.top` 解析为 `127.0.0.1`，证书 SAN 匹配、系统链受信任且在有效期内。
- 默认 `require_tls=true` 完成 TLS、auth、session open/describe 和挂载。
- `require_tls=false` 连接同一 TLS server 时仍完成 TLS 与挂载。
- 使用 `127.0.0.1` 连接域名证书时按预期失败，没有降级明文。
- 挂载持续在线，heartbeat 与宿主状态无协议失败。

最终抓包记录：

- 安装 Npcap 后，使用 `vm_win11-admin` 在 `\Device\NPF_Loopback` 上运行 dumpcap，并按 `tcp port 9736` 过滤。
- 抓包文件位于 `C:\Users\0\Desktop\client-tls-test\client-tls-loopback-final.pcapng`，共记录 `1023` 个数据包。
- 抓包依次确认明文 HelloRequest、携带 `tls: true\r\n` 的 HelloResponse、TLS ClientHello、TLS ServerHello 和后续 encrypted application data。
- 线序最终确认是 `TCP -> plaintext Hello -> tls: true -> TLS handshake -> encrypted transport`。
- gateway/whole server 与 rust-cli 仍使用普通 `vm_win11` 入口运行，只有 dumpcap 使用 `vm_win11-admin`。

## 15. 开发原则复核

2026-07-12 按 [开发原则](../development/development-principles.md) 复核后的结论：

- `require_tls=false` 来自明确的运行时需求，且不改变 server 声明 TLS 后必须握手的唯一决策，不属于为未来假设增加的兼容平台。
- capabilities 的严格 UTF-8 和语法检查集中在 Hello/bootstrap 边界，符合边界闸口原则。
- TLS/明文 transport 共用一个 I/O owner，没有复制连接状态或建立两套数据面，符合单一真实来源原则。
- 连接池按 `(endpoint, require_tls)` 持有连接，安全策略不同的调用不会共享一个含义分叉的连接事实。
- 正式 gateway/whole runtime 强制要求 TLS，测试 plaintext 入口均有明确测试命名，没有产品配置可以把正式 server 切回明文。
- Go、network-core 和 rust-cli 测试覆盖了非法 capability、默认强制、失败不降级、名称验证、资源关闭和 frame boundary 调度，符合风险跟随测试原则。

本次复核发现一项需要随 server 配置收口删除的结构欠账：

- `gateway.NewRuntime` 和 `storer.NewWholeRuntime` 当前仅返回“TLS runtime is required”错误，实际正式入口另命名为 `WithClientTLS`。这种旧入口错误壳违反激进更新与删除优先原则；配置收口时应删除错误壳，并把唯一正式构造入口恢复为直接、无后缀的名称。

除此之外，未发现 client TLS 当前行为存在违反极简核心、单一真实来源、边界闸口或测试覆盖原则的项目。此前抓包失败记录已经由最终 Npcap loopback 成功结果替换，避免违反文档跟随实现原则。
