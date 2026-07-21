# Transport

## 定位

本文档只定义 bootstrap 与 framed transport 的协议边界，不定义认证、路由、会话和宿主策略。

固定分层口径：

- transport 层只定义包边界与当前帧的实际长度
- transport 属于连接级能力，建立在 TCP 字节流之上
- business connection 复用、request 并发和 notice 交错，都建立在 transport 已经提供稳定帧边界这件事上
- 业务层自己定义 `ReadAt / WriteAt`、`auth`、`notice` 等消息语义
- transport 不参与解释业务层的长度限制、状态码或 metadata 语义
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

客户端入口只接受规范化 `server_url`：`zydn` 固定走明文顺序，`zydns` 固定走 TLS 顺序。TLS 模式不通过 Hello 协商；TLS 握手和 Hello 各自使用 `5s` 超时，任一步失败都直接关闭连接，不允许降级或回退明文。

### Hello 帧头

`Hello` 不属于 transport 帧，它自带独立头部：

```text
12 bytes
```

| 偏移 | 长度 | 字段 | 类型 | 说明 |
| --- | --- | --- | --- | --- |
| `0` | 4 | `magic` | `bytes[4]` | 固定 `YDHL` |
| `4` | 1 | `version` | `u8` | 当前固定 `1` |
| `5` | 1 | `message_type` | `u8` | `1=request`, `2=response` |
| `6` | 2 | `status` | `u16` | request 固定 `0` |
| `8` | 4 | `body_len` | `u32` | body 长度，大端 |

body 最大 `65536` 字节。

### Hello 消息体边界

`Hello` request body 和成功 response body 当前固定为空。非空 body 属于 bootstrap 失败；TLS 模式由连接入口在 Hello 之前决定，不通过 capability 协商。

### Hello 状态码

| 码值 | 含义 |
| --- | --- |
| `0` | `OK` |
| `1` | 协议版本不匹配 |
| `2` | bootstrap 请求非法 |

### Bootstrap 错误边界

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

固定口径：

- `Hello` 仍然不属于 transport 帧
- `Hello` 只负责连接级 bootstrap，不承载 route 注册语义
- bootstrap 成功后才进入 framed transport
- transport 上的第一笔业务消息固定是 `StorerRegister`
- `storer.tls_enabled` 是拨号端唯一 TLS 开关；关闭时不加载 cert/key/CA
- storer 使用系统 CA 加部署配置的 CA 验证 gateway，并使用 `gateway_addr` 的 host 做 endpoint identity 校验
- gateway 是否要求客户端证书由 storer-facing listener 的 CA 配置决定；启用 TLS 后握手失败不允许降级为明文注册
- TLS 握手默认超时为 `5s`

## Framed Transport

bootstrap 完成后进入统一 transport：

```text
frame = u16be payload_size_m1 + payload[payload_size_m1 + 1]
```

约束：

- 长度头 `2` 字节，大端
- `payload_size_m1 + 1` 就是当前业务帧的实际 payload 长度
- payload 实际长度范围为 `1..65536`
- 不存在空 payload

## Transport 职责

transport 只负责：

1. 读取长度头
2. 读取完整 payload
3. 把完整 payload 交给上层
4. 把上层给出的完整 payload 写回对端

它不负责：

- 请求响应配对
- `auth_id / session_id` 解释
- 业务层 I/O 长度约束
- 心跳决策
- metadata 语义
- 多帧业务重组

## 并发要求

transport 必须支持一条连接上的全双工并发收发：

- 可以连续发送多个 request
- response 允许乱序返回
- notice 可以与 response 交错到达

乱序与配对由业务层 header 处理，不由 transport 决定。

## 发送调度要求

虽然 transport 不解释业务 body 语义，但 connection 级 transport runtime 必须给上层提供一条“不改 wire format 的控制帧优先发送”能力。

- 当前 frame 一旦开始写出，长度头和 payload 必须完整发完
- 优先级裁决只发生在下一帧选择阶段
- 实现至少区分 `urgent control` 与 `normal` 两类本地出站序列
- 若 `urgent control` 非空，则下一帧先发 `urgent control`，否则发 `normal`
- 这条规则只改变本地发送顺序，不改变 frame 颗粒、长度编码或业务 header/body
- 哪些业务帧被上层定义为 `urgent control`，由各边界业务协议文档单独规定，不在本页枚举具体 op
- 普通业务帧不应绕过上层定义的控制帧闸口进入 `urgent control`
- 这条要求同时适用于主动发起的控制请求和接受侧生成的控制响应
- 若网络已经慢到单个 `64 KiB` frame 会长时间占住发送窗口，`urgent control` 也不负责拯救该链路；实现可以直接判定这条 connection 不适合继续服务
