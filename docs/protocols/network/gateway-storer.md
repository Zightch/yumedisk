# Gateway-Storer

## 定位

本文档定义外部 `gateway <-> storer` 网络边的业务协议。

这里的 `storer` 指 route provider，不涉及某个程序如何部署 `whole`。`whole` 属于 server 实现策略，见 [Server 实现文档](../../projects/server/network.md)。

## 连接方向

固定方向：

```text
storer ----主动连接----> gateway
```

在这条边上：

- 不定义 client-facing `auth_id`
- 不定义 `disk_id` 级多路选择后的二次路由

固定主链为：

```text
TCP
  -> optional TLS (storer tls_enabled)
  -> Hello/bootstrap
  -> transport
  -> StorerRegister
  -> SessionOpen / CompactRenegotiate / SessionResume / SessionDescribe / ReadAt / WriteAt / SessionCloseNotice
```

其中：

- `storer.tls_enabled` 是拨号端唯一 TLS 开关；关闭时证书与 CA 路径不会被加载
- TLS 开启时先完成握手，再在 TLS 流内进行 Hello；关闭时在原始 TCP 流内直接 Hello
- Hello 请求和成功响应 body 固定为空，不承担 TLS capability 探测或切层
- gateway 未配置客户端 CA 时使用单向 TLS；配置客户端 CA 后要求并验证 storer 客户端证书
- `StorerRegister` 只负责 route 身份绑定，不再承担“是不是正常 gateway”的第一道识别职责

一次成功注册后，该 route connection 绑定一次声明的 `disk_id`。

在这条边上，gateway 同样是混合模型：

- 控制面
  - `StorerRegister / SessionOpen / LinkHeartbeat`
- 共享数据面代理
  - `SessionDescribe / ReadAt / WriteAt`
- 生命周期 notice 桥接
  - `SessionCloseNotice / SessionDataChangedNotice`

## 通用业务头

`gateway-storer` 与 `client-gateway` 共用同一套 `24` 字节业务头与大端整数规则，见 [client-gateway](client-gateway.md)。

注意：

- `Hello/bootstrap` 不属于这套业务头
- 从 `StorerRegister` 开始，后续所有业务消息都运行在完成 bootstrap 的 transport 之上

本边额外使用的操作码只有：

| 码值 | 名称 | 方向 |
| --- | --- | --- |
| `0x20` | `StorerRegister` | req/resp |
| `0x21` | `LinkHeartbeat` | req/resp |
| `0x03` | `SessionOpen` | req/resp |
| `0x04` | `SessionDescribe` | req/resp |
| `0x05` | `SessionCloseNotice` | notice |
| `0x06` | `SessionDataChangedNotice` | notice |
| `0x07` | `SessionPause` | req/resp |
| `0x08` | `SessionResume` | req/resp |
| `0x09` | `CompactRenegotiate` | req/resp |
| `0x10` | `ReadAt` | req/resp |
| `0x11` | `WriteAt` | req/resp |

## 连接层控制调度

在这条边上，以下消息视为控制帧：

- `StorerRegister` request/response
- `SessionOpen` request/response
- `SessionDescribe` request/response
- `SessionPause` request/response
- `SessionResume` request/response
- `CompactRenegotiate` request/response
- `LinkHeartbeat` request/response
- `SessionCloseNotice`

发送要求见 [连接层发送调度](README.md#连接层发送调度)。

## StorerRegister

### 作用

`StorerRegister` 只解决三件事：

1. 让 gateway 认证这条 route connection 是否可信
2. 让 gateway 知道这条 route 对应哪个 `disk_id`
3. 让 gateway 获得该 route 的认证材料

它不再承担：

- 连接级协议识别
- hello/version 协商
- future TLS 切层决策

### 请求 body

| 顺序 | 字段 | 类型 | 说明 |
| --- | --- | --- | --- |
| `1` | `gateway_token_len` | `u16` | token 长度 |
| `2` | `gateway_token` | `bytes[N]` | route trust token |
| `3` | `disk_id` | `ASCII[16]` | route 绑定 disk |
| `4` | `auth_verifier` | `bytes[64]` | 认证校验材料 |

### 成功响应

- `status_code = OK`
- 响应 body 当前协议不要求固定内容

### 成功后的绑定事实

一旦注册成功，协议层承认以下事实：

- 这条 route connection 绑定声明的 `disk_id`
- gateway 后续可在该 route 上发 `SessionOpen / SessionPause / SessionResume / CompactRenegotiate / SessionDescribe / ReadAt / WriteAt`

## Route-Facing SessionOpen

在这条边上，`SessionOpen` 不再携带 `auth_id`。

### 请求

- header `session_id = 0`
- body 为空

含义为：

- 在当前 route 上为已绑定的盘打开一个上游 session

### 成功响应

协议层最小成功结果固定为：

- `status_code = OK`
- 响应头 `session_id = upstream_session_id`
- 响应体为空

打开成功后的 upstream session 处于 Paused，compact 版本为 `0`。

### 失败响应

协议层只定义 open 失败这一事实，不定义统一失败业务语义。

## Route-Facing 会话控制

`SessionPause` / `SessionResume` / `CompactRenegotiate` 由 gateway 在 client 请求到达时转发到该 session 所在的 route。请求与成功响应的 body 形状与 [client-gateway](client-gateway.md) 相同：

- `SessionPause` / `SessionResume`：请求 body 和成功响应 body 都为空
- `CompactRenegotiate`：请求携带 client 版本集；成功响应携带 `selected_compact_version`、`warning` 和完整服务端版本集
- 版本由 storer 选择；gateway 把选中的版本记录为这条 session 在 client-facing 连接上的当前版本
- gateway 是每个 session 的透明、按序转发者：`SessionPause` 请求在 gateway 的 writer 上走 normal（有序）通道，并且只有在 client 侧读循环标记的所有 Pause 之前 data 请求都已进入该 writer 后才发送，因此 storer 会在这些 data 帧之后读到 Pause；`SessionResume` / `CompactRenegotiate` 仍走 urgent 通道，client 串行发送控制请求，控制帧之间仍按序
- storer 只有在 session 的已准入 data 请求全部排空（request 被读入到 response 入队）后才安装 renegotiate 选中的新版本；读和写共用这个计数，没有 read-time version capture。这个排空等待是 close-aware 的：如果该 session 的 close barrier 已经开始，等待立即返回失败，不要求 `dataPending` 归零；storer 不安装版本并按 session 级失败应答，lifecycle lane 随后仍能处理排队的 close notice。
- `SessionPause` 的成功响应不等待 storer 侧已准入的数据任务完成：storer 在读到 Pause 之前准入的请求继续执行，它们的响应可以被扣住到 `SessionResume` 之后
- Pause 之后才到达的 `ReadAt` / `WriteAt` 返回 `StatusSessionPaused (0x1204)`；Pause 之前已经发出的请求不会因此失败
- `SessionPause` 没有 storer 侧排空预算，也不返回 `StatusSessionActive (0x1205)`
- `SessionResume` 成功后，storer 恢复发送该 session 的读写响应
- client 从发出 `SessionPause` 到收到响应仍然只有 5 秒控制预算；这份预算覆盖 gateway 的入队 barrier 和两跳转发，不包含 storer 侧等待数据任务完成。`CompactRenegotiate` 自己也有 5 秒控制预算，storer 在安装版本前的 data 排空在这个预算内完成；超时由 client 控制预算收口。gateway barrier 超时时按 session 级失败返回 `StatusSessionUnavailable (0x1201)`。storer 的排空等待只有两个出口：`dataPending` 归零，或该 session 的 close 已开始 / runtime 停止；不设任意超时。

## Route-Facing SessionDescribe

### 请求

- header `session_id` 为目标 `storer_session_id`
- body 固定为空

### 成功响应

成功响应 body 与 `client-gateway` 的 `SessionDescribe` 完全一致，见 [client-gateway](client-gateway.md)。

metadata 由 `storer` 提供，gateway 只负责按 session 映射转发。

补充说明：

- gateway 在这条边上不生成第二套 route-facing metadata body
- `SessionDescribe` 的业务 body 与 `status_code` 语义，应在 `client-gateway` 与 `gateway-storer` 两条边上保持一致

## 共享数据面

注册成功后，这条边承载：

- `SessionDescribe`
- `SessionPause`
- `SessionResume`
- `CompactRenegotiate`
- `ReadAt`
- `WriteAt`
- `SessionDataChangedNotice`
- `SessionCloseNotice`

字段格式与 [data-plane](data-plane.md) 一致。

此处的 `session_id` 是 storer 自己的会话标识，不等于 client 看到的 `session_id`。

补充说明：

- 对 `SessionDescribe / ReadAt / WriteAt`，gateway 在这条边上只做：
  - `request_id` 映射
  - `session_id` 映射
  - route 发送与接收
- gateway 不在这条边上重新解释这些 op 的业务 body 或 `status_code`

失败处理：

- hello 失败时，不进入 register 和 data plane
- register 失败时，不建立 route connection
- heartbeat 只服务已经完成 register 的连接

## SessionCloseNotice

在这条边上，协议层允许：

- `gateway -> storer`
- `storer -> gateway`

主动发出 `SessionCloseNotice`。

notice body 与 `reason_code` 定义见 [data-plane](data-plane.md)。

补充说明：

- `gateway -> storer` 的 close 可以来自：
  - client close 的桥接
  - gateway 本地故障时的合成 close
- `storer -> gateway` 的 close 可以表示上游 session 主动关闭事实
- `SessionCloseNotice` 是终止型控制帧，发送要求见 [连接层发送调度](README.md#连接层发送调度)
- `reason_code` 只说明关闭事实来源，不区分该 close 是直接产生、经中间层桥接，还是由中间层合成

## SessionDataChangedNotice

### 主动发起

在这条边上，当前方向固定为：

- `storer -> gateway`

### notice body

- 固定为空

### 语义

- `SessionDataChangedNotice` 是 dedicated data notice，不复用 close
- notice 头 `session_id` 为目标 `storer_session_id`
- 它只表达目标 session 对应 backend 的数据内容已经变化
- 它不表示 session 已失效
- 它不等待回复
- gateway 在这条边上只做 session 映射桥接，不改变 notice body 语义

## LinkHeartbeat

### 方向

当前固定只有一个方向：

- `gateway -> storer`

不存在：

- `storer -> gateway` 主动心跳
- session-scoped heartbeat
- 第三条心跳分支

### body

固定长度 `8` 字节：

| 偏移 | 长度 | 字段 | 类型 |
| --- | --- | --- | --- |
| `0` | 8 | `nonce` | `u64` |

成功响应必须回显同一个 `nonce`。

`LinkHeartbeat` 的 request 与 response 属于控制帧，发送要求见 [连接层发送调度](README.md#连接层发送调度)。

## Route 失效事实

协议层只定义以下事实：

- route transport 断开时，该 route 下 session 全部失效
- `LinkHeartbeat` 失败时，该 route 可以被判定为失效
- route 失效后，gateway 不能再把新的 `SessionOpen / SessionPause / SessionResume / CompactRenegotiate / SessionDescribe / ReadAt / WriteAt` 发到该 route
- `storer` 不对 session 维护独立 TTL；session 生命周期由 `SessionCloseNotice`、route 失效和 connection 断开决定

至于：

- gateway 如何撤销 grant
- gateway 如何发送 `SessionCloseNotice`
- storer heartbeat 超时后是否退出

由 server 实现文档定义。
