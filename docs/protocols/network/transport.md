# Transport

## 定位

本文档只定义 bootstrap 与 framed transport，不定义认证、路由、会话和宿主策略。

分层约定：

- transport 只做帧定界：读 4 字节长度，读剩下的 payload，交给业务，然后直接开始下一轮读
- 写方向只接收完整 payload，写长度和 payload；不检查、不改写 payload
- transport 不认识 `proto` header、opcode、session、request_id、压缩码、pause 或版本
- 业务连接层和会话层负责队列、优先级、请求配对、pause、版本和压缩改写
- 业务层自己定义 `ReadAt / WriteAt`、`auth`、`notice` 等消息语义
- 以后讨论业务协议时，不应再把 transport 细节混进业务 body 语义里

两条网络边共用同一套 transport：

- `client <-> gateway`
- `gateway <-> storer`

区别只在 bootstrap。

## Client-Gateway Bootstrap

`client -> gateway` 的明文顺序固定为：

```text
TCP
  -> HelloRequest
  -> HelloResponse
  -> framed transport
  -> client-gateway business protocol
```

TLS 顺序固定为：

```text
TCP
  -> TLS
  -> HelloRequest
  -> HelloResponse
  -> framed transport
  -> client-gateway business protocol
```

客户端入口只接受规范化 `server_url`：`zydn` 固定走明文顺序，`zydns` 固定走 TLS 顺序。TLS 模式不通过 Hello 协商；TCP 连接、TLS 握手和 Hello 共用同一个 `5s` bootstrap deadline（从连接建立开始计时），每一步只使用剩余时间，不允许各步骤重新获得一个新的 `5s`。任一步失败或总预算耗尽都直接关闭连接，不允许降级或回退明文。

明文模式同样受这个共享 `5s` bootstrap budget 约束：Hello 的读/写 timeout 设置为该步骤开始时的剩余时间，而不是固定的 `5s`。超时会返回连接错误并关闭连接，不会让不发送 Hello 的连接保持一个 goroutine 和一个 fd。每个 listener 同时服务的连接数有上限（默认 `1024`），达到上限后暂停 accept，多出的连接停留在内核 backlog，不会在进程内继续堆积 goroutine 和 fd。

### Hello 帧头

`Hello` 不属于 transport 帧，它自带独立头部：

```text
12 bytes
```

| 偏移 | 长度 | 字段 | 类型 | 说明 |
| --- | --- | --- | --- | --- |
| `0` | 4 | `magic` | `bytes[4]` | 固定 `YDHL` |
| `4` | 1 | `version` | `u8` | 当前固定 `2` |
| `5` | 1 | `message_type` | `u8` | `1=request`, `2=response` |
| `6` | 2 | `status` | `u16` | request 固定 `0` |
| `8` | 4 | `body_len` | `u32` | body 长度，大端 |

body 最大 `65536` 字节。

### Hello 消息体范围

`Hello` request body 和成功 response body 当前固定为空。非空 body 属于 bootstrap 失败；TLS 模式由连接入口在 Hello 之前决定，不通过 capability 协商。

### Hello 状态码

| 码值 | 含义 |
| --- | --- |
| `0` | `OK` |
| `1` | 协议版本不匹配 |
| `2` | bootstrap 请求非法 |

### Bootstrap 错误处理

以下错误不进入 transport：

- `Hello` 头非法
- `Hello` 版本不匹配
- 在完成 bootstrap 前就发送业务帧
- TLS 模式与 `server_url` scheme 不匹配

## Gateway-Storer Bootstrap

`storer -> gateway` 的顺序固定为：

```text
TCP
  -> optional TLS（由 storer tls_enabled 决定）
  -> HelloRequest
  -> HelloResponse
  -> framed transport
  -> gateway-storer business protocol
```

这条边与 `client-gateway` 复用同一套 `Hello/bootstrap` 协议格式。

固定约定：

- `Hello` 仍然不属于 transport 帧
- `Hello` 只负责连接级 bootstrap，不承载 route 注册语义
- bootstrap 成功后才进入 framed transport
- transport 上的第一笔业务消息固定是 `StorerRegister`
- `storer.tls_enabled` 是拨号端唯一 TLS 开关；关闭时不加载 cert/key/CA
- storer 使用系统 CA 加部署配置的 CA 验证 gateway，并使用 `gateway_addr` 的 host 做 endpoint identity 校验
- gateway 是否要求客户端证书由 storer-facing listener 的 CA 配置决定；启用 TLS 后握手失败不允许降级为明文注册
- TLS 握手默认超时为 `5s`
- 明文注册同样受 `5s` Hello 读超时约束；gateway 的 storer listener 与 client listener 一样，同时服务的连接数上限默认 `1024`

## Framed Transport

bootstrap 完成后进入统一 transport：

```text
frame = u32be payload_size_m1 + payload[payload_size_m1 + 1]
```

约束：

- 长度头 `4` 字节，大端
- `payload_size_m1 + 1` 就是当前业务帧的实际 payload 长度
- payload 实际长度范围为 `1..66560`
- 不存在空 payload

`FrameDecoder::push` 的半帧、粘帧和非法长度等测试边界见 [rust-cli 网络实现 - 帧解码测试范围](../../projects/rust-cli/network.md#帧解码测试范围)。

## Transport 职责

transport 只负责：

1. 读取 4 字节长度头
2. 读取完整 payload
3. 把完整 payload 交给业务
4. 立即开始下一轮读取；业务接收函数只入队并返回，不在读取循环里处理 payload
5. 写方向接收完整 payload，写长度和 payload

它不负责：

- 请求响应配对
- `auth_id / session_id` 解释
- 业务层 I/O 长度约束
- 心跳决策
- metadata 语义
- 多帧业务重组
- 队列、优先级、pause、版本和压缩改写

## 并发要求

一条连接必须支持全双工并发收发：

- 可以连续发送多个 request
- response 允许乱序返回
- notice 可以与 response 交错到达

乱序与配对由业务连接层处理，不由 transport 决定。

## 连接层发送调度

连接层队列、优先级和发送调度属于各实现的业务策略，不在 transport 定义。server 侧实现见 [server 网络实现](../../projects/server/network.md#当前连接层发送优先级约定)；各协议边的控制帧清单分别见 [client-gateway](client-gateway.md) 和 [gateway-storer](gateway-storer.md)。
