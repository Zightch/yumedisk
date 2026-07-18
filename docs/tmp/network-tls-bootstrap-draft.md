# 网络 TLS 与 URL Bootstrap 重构草案

## 1. 文档定位

本文档记录下一轮 network TLS 与 bootstrap 重构的设计草案，覆盖：

- `client <-> gateway/whole` 的 `server_url`、连接复用和 TLS 决策
- `gateway <-> storer` 的 TLS 决策与配置边界
- TLS 从 Hello 之后移动到 Hello 之前
- Hello 请求与响应负载收回空值
- 证书配置、加载失败和进程退出边界

本文档位于 `docs/tmp/`，当前只作为实施前草案，不代表现有代码已经完成对应修改。正式实现完成后，应同步更新 `docs/protocols/`、`docs/projects/` 和相关 README，并按仓库工作流归档进度。

## 2. 设计目标

本轮重构目标是让每条连接的 TLS 决策只有一个真实来源，并删除现有的 Hello capability 升级和客户端强制 TLS 策略体系。

固定目标：

- 客户端不再单独理解或维护 `require_tls`
- `client <-> gateway/whole` 只通过 `server_url` scheme 决定是否使用 TLS
- `gateway -> storer` 拨号端只通过 `tls_enabled` 决定是否使用 TLS
- server listener 只通过本地 cert/key 是否成对配置决定是否使用 TLS
- TLS 模式一旦确定就不允许回退明文
- Hello 不再承担 TLS capability 协商
- 非法 URL 和非法配置在唯一入口集中拒绝
- 不为旧 `server_addr + require_tls` 结构保留双轨兼容

## 3. Client Server URL

### 3.1 字段替换

客户端侧原有 `server_addr` 整体替换为 `server_url`。

允许的形式只有：

```text
zydn://domain:port
zydn://ipv4:port
zydn://[ipv6]:port
zydns://domain:port
zydns://ipv4:port
zydns://[ipv6]:port
```

其中：

- `zydn` 表示明文 TCP
- `zydns` 表示 TCP 上直接进入 TLS
- host 和 port 都必须存在
- port 必须是可连接的有效端口
- IPv6 必须使用方括号

### 3.2 明确拒绝

当前版本不支持 URL 扩展语义，以下输入直接视为非法：

- path
- query
- fragment
- userinfo
- 缺失 host
- 缺失 port
- 非法 IPv4 或 IPv6
- `zydn`、`zydns` 之外的 scheme

示例：

```text
zydn://127.0.0.1:9736                  valid
zydns://test.staticplant.top:9736     valid
zydn://[2001:db8::1]:9736             valid

zydn://127.0.0.1:9736/path             invalid
zydn://127.0.0.1:9736?key=value        invalid
zydn://127.0.0.1:9736#fragment         invalid
zydn://user@127.0.0.1:9736             invalid
zydn://127.0.0.1                       invalid
https://127.0.0.1:9736                 invalid
```

### 3.3 规范化与连接键

`server_url` 必须在客户端输入边界通过结构化 URL parser 解析，不使用字符串切割拼装 host、port 或 TLS 状态。

解析后的连接键固定为规范化的完整 `scheme://authority`：

```text
zydn://127.0.0.1:9736
zydns://127.0.0.1:9736
```

连接复用规则：

- 相同规范化 scheme、host、port 复用现有 connection
- scheme 不同，即使 host 和 port 相同，也必须建立新 TCP connection
- 域名按 URL host 规范化结果判别
- IPv4 和 IPv6 按解析后的规范形式判别
- 不把 DNS 最终解析出的 IP 地址作为连接池键

示例：

```text
zydn://127.0.0.1:9736 != zydns://127.0.0.1:9736
```

TLS endpoint identity 使用 URL 中的 host：

- 域名用于 SNI 和 DNS SAN 验证
- IPv4 或 IPv6 用于 IP SAN 验证
- IPv6 做身份验证时不携带 URL 方括号

## 4. Client-Gateway Bootstrap

### 4.1 明文连接

`zydn` 的固定顺序为：

```text
TCP
  -> HelloRequest(empty body)
  -> HelloResponse(empty body)
  -> framed transport
  -> client-gateway business protocol
```

### 4.2 TLS 连接

`zydns` 的固定顺序为：

```text
TCP
  -> TLS handshake
  -> HelloRequest(empty body)
  -> HelloResponse(empty body)
  -> framed transport
  -> client-gateway business protocol
```

固定约束：

- 客户端不再发送 `require_tls`
- 客户端不再从 HelloResponse 解析 `tls: true`
- HelloResponse 不再携带 server capabilities
- TLS 握手失败时直接关闭 connection
- `zydns` 不允许回退为 `zydn`
- `zydn` 不允许在收到其他响应后再升级 TLS
- URL scheme 与 listener 实际模式不匹配时，连接失败就是预期行为

### 4.3 Listener 模式

gateway `[client]` 与 whole `[whole]` listener 使用同一规则：

- cert/key 都未配置：listener 接受明文 Hello
- cert/key 同时配置：listener 在 TCP accept 后先完成 TLS，再读取 Hello
- cert/key 只配置一个：启动失败
- 不通过首包嗅探同时兼容明文与 TLS
- 不通过 Hello capability 决定后续是否升级 TLS

## 5. Gateway-Storer Bootstrap

### 5.1 地址结构

`gateway -> storer` 链路保留现有 `gateway_addr` 地址结构，不改为 `zydn/zydns` URL。

拨号端新增：

```toml
tls_enabled = true
```

`tls_enabled` 是 storer 拨号端是否使用 TLS 的唯一决策源。

### 5.2 拨号顺序

`tls_enabled=false`：

```text
TCP
  -> HelloRequest(empty body)
  -> HelloResponse(empty body)
  -> framed transport
  -> StorerRegister
```

`tls_enabled=true`：

```text
TCP
  -> TLS handshake
  -> HelloRequest(empty body)
  -> HelloResponse(empty body)
  -> framed transport
  -> StorerRegister
```

固定约束：

- TLS 失败不允许回退明文
- HelloResponse 不再声明 TLS capability
- transport 上的第一笔业务消息仍然是 `StorerRegister`
- gateway token 仍然只在 bootstrap 完成后的 register 中发送

### 5.3 拨号端证书和 CA

storer 拨号端的配置语义固定为：

- `tls_enabled` 决定是否进入 TLS
- cert/key 不是启用 TLS 的条件
- cert/key 同时配置时，作为可选 mTLS 客户端身份
- cert/key 可以都不配置，此时仍可使用单向 TLS
- `tls_ca_file_paths` 可以为空，此时只使用系统 CA
- `tls_ca_file_paths` 非空时，继续追加到系统 CA 池

当 `tls_enabled=false` 时：

- cert/key/CA 路径允许继续保留在配置中
- 不读取这些文件
- 不解析这些文件
- 不因这些文件暂时不存在或内容非法而阻止启动
- 后续重新启用 TLS 时才进行实际加载

cert/key 的组合约束不受 `tls_enabled` 影响：

- 要么都不填写
- 要么同时填写
- 只填写其中一个时，仍然属于配置错误并在启动时退出

这允许用户预先保留完整 TLS 文件路径并临时关闭 TLS，而不需要下次重新输入路径。

### 5.4 Gateway Storer Listener

gateway `[storer]` listener 继续由本地 cert/key 决定模式：

- cert/key 都未配置：接受明文 Hello
- cert/key 同时配置：先完成 TLS，再读取 Hello
- cert/key 只配置一个：启动失败
- `tls_ca_file_paths` 非空时，沿用现有逻辑要求并验证 storer 客户端证书
- `tls_ca_file_paths` 为空时，不要求 storer 客户端证书

gateway listener 与 storer 拨号端的 TLS 配置必须由部署者保持一致。不一致时连接失败，不增加探测、协商或降级路径。

## 6. Hello 协议收束

Hello 头部格式、版本和状态码保持现有定义，消息体收束为：

- HelloRequest body 固定为空
- 成功的 HelloResponse body 固定为空
- 非空 HelloRequest body 视为非法请求
- 成功响应中的非空 body 视为非法 HelloResponse
- 删除 `tls: true` capability
- 删除 capability encoder、parser 和相关错误类型

两条网络边使用相同的空负载 Hello：

- `client <-> gateway/whole`
- `gateway <-> storer`

TLS 是否存在已经在进入 Hello 之前确定，Hello 不再参与 transport security 决策。

## 7. 配置与启动错误

### 7.1 配置组合错误

以下情况在配置入口直接拒绝：

- cert 已填写但 key 未填写
- key 已填写但 cert 未填写
- `tls_enabled` 不是合法布尔值
- TLS 模式需要解析 endpoint identity，但 `gateway_addr` 无法提取合法 host

其中 storer 拨号端即使 `tls_enabled=false`，cert/key 仍必须满足成对填写约束。

### 7.2 TLS 文件加载错误

只在对应 TLS 模式实际启用时加载文件。

cert/key 使用运行库现有 X.509 key pair 加载能力。以下错误属于启动硬错误：

- 文件不存在或无法读取
- 文件不是可识别的 PEM
- certificate 无法解析
- private key 无法解析或格式不受支持
- certificate 与 private key 不匹配
- 配置的 CA 文件无法按现有 CA 逻辑加载
- 系统 CA 池无法加载

当前不额外做以下启动期预检：

- certificate 已过期
- certificate 尚未生效
- SAN 是否匹配未来连接地址
- EKU 或 KeyUsage 是否适合具体对端
- 完整证书链是否能被未来对端信任
- 远端是否接受客户端证书

这些问题在具体 TLS 握手发生时暴露，不提前建立额外证书策略层。

### 7.3 退出行为

配置组合或已启用 TLS 的文件加载失败时：

- 向 stdout 输出明确错误
- 不进入 listener accept 或 outbound reconnect 主循环
- 以非零退出码结束程序
- 错误信息包含配置字段或文件路径上下文

不允许把确定性的本地配置错误延迟到后台 goroutine 中反复重试。

## 8. 客户端状态删除与替换

客户端侧应直接删除以下旧状态和行为：

- `NetworkConnectionConfig.require_tls`
- `NetworkClientError::TlsRequired`
- `server_addr -> require_tls` 持久化表
- import 侧单独维护的 `server_addr` 输入和派生逻辑
- undecided TLS server 集合
- undecided TLS 启动决策流程
- 创建网络盘中的“强制 TLS”开关
- TLS policy 查询与提交 command
- draft、import、restore、rescan 中的 `require_tls` 参数
- 同地址不同 `require_tls` 的 connection pool 冲突检查

对应替换为：

- 网络盘持久化 `server_url`
- import entry 直接产出 `server_url`
- connection pool 使用规范化 `scheme://authority` 键
- TLS 行为只从 `server_url` scheme 派生
- import、draft、restore、rescan 全部只传递 `server_url`，不再拆成 `server_addr + require_tls`
- import 后续进入和现有客户端一致的 connection 获取流程：先解析 `server_url`，再按规范化 `scheme://authority` 判定复用或新建连接
- import 不保留额外的连接复用分支或特殊键规则

旧 `server_addr + require_tls` 配置不保留长期兼容分支。具体实施时应选择一次性替换配置结构，并对无法解析的新结构给出明确错误。

## 9. 边界测试

### 9.1 URL 测试

- 域名、IPv4、IPv6 的 `zydn` 和 `zydns` 合法输入
- 缺失端口、非法端口和非法 host
- path、query、fragment、userinfo 全部拒绝
- 不同 scheme 不复用 connection
- 相同规范化 scheme、host、port 复用 connection
- 域名与 IP 的 TLS server name 提取正确

### 9.2 Bootstrap 顺序测试

- 明文链路严格为 `TCP -> Hello -> transport`
- TLS 链路严格为 `TCP -> TLS -> Hello -> transport`
- TLS listener 收到明文 Hello 时失败
- 明文 listener 收到 TLS ClientHello 时失败
- TLS 握手失败后没有明文重试
- Hello 请求和成功响应 body 均为空
- 非空 Hello body 被拒绝

### 9.3 配置测试

- listener cert/key 都为空时启动明文模式
- listener cert/key 成对有效时启动 TLS 模式
- listener cert/key 缺一项时 stdout 报错并退出
- storer `tls_enabled=true` 且无 cert/key/自定义 CA 时使用系统 CA 建立单向 TLS
- storer `tls_enabled=true` 且配置 cert/key 时可参与 mTLS
- storer `tls_enabled=false` 时保留 cert/key/CA 路径但不访问文件
- storer `tls_enabled=false` 且 cert/key 缺一项时仍拒绝配置
- 重新启用 TLS 后，原先保留的非法文件在加载阶段报错

### 9.4 集成测试

- client `zydn` 到明文 gateway/whole 成功
- client `zydns` 到 TLS gateway/whole 成功
- client scheme 与 listener 模式不匹配时失败
- gateway-storer 明文链路成功 register 和数据面读写
- gateway-storer 单向 TLS 成功 register 和数据面读写
- gateway-storer mTLS 成功 register 和数据面读写
- gateway-storer `tls_enabled` 与 listener 模式不匹配时失败
- TLS 模式下 gateway token 不出现在明文 TCP payload 中

## 10. 文档同步范围

实现完成时至少同步以下正式文档：

- `docs/protocols/network/transport.md`
- `docs/protocols/network/client-gateway.md`
- `docs/protocols/network/gateway-storer.md`
- `docs/projects/server/network.md`
- `docs/projects/tauri-client/network.md`
- `docs/projects/tauri-client/README.md`
- `docs/projects/rust-cli/network.md`
- `server/README.md`

现有描述 `Hello -> TLS`、`tls: true` capability、`require_tls`、强制 TLS 开关和 undecided TLS 的正式口径都需要删除，不能与新协议并存。

## 11. 开发原则约束

本轮实施遵守 `docs/development/development-principles.md`：

- 极简核心：当前 URL 不支持 path/query，不提前设计扩展 payload
- 激进更新：直接替换旧 TLS capability 和 `require_tls` 体系
- 单一真实来源：每个方向只有一个 TLS 决策源
- 边界闸口：URL、配置组合和启用状态下的文件加载集中校验
- 删除优先：删除旧 capability、旧状态、旧 UI 和旧错误分支
- 测试覆盖：覆盖协议顺序、配置组合、模式不匹配和无降级行为
- 文档跟随实现：实现完成后正式文档只保留当前唯一口径

实施阶段继续遵守 `docs/development/workflow.md` 的单步停止要求：每完成一个可独立验收的子步骤，立即完成测试、进度归档、正式文档同步、提交和当前草案收束，然后停止等待下一步确认。
