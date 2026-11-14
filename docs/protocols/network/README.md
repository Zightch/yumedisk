# 网络协议

## 定位

`docs/protocols/network` 只定义网络协议本身：

- bootstrap 与 transport 的分工
- wire header / body / 字段语义
- 消息方向、时序与失效事实
- `connection / request_id / auth_id / session_id / disk_id` 的协议含义

分层约定：

- `TCP` 提供字节流
- `transport` 在连接级把字节流切成有边界的小帧
- `connection` 建立在 bootstrap 完成后的 transport 之上，承载并发 request/response/notice
- 业务协议只讨论业务 header/body 与状态语义，不再混入 transport 细节

这里不定义：

- rust-cli 的对象结构和清理策略
- gateway 程序或 storer 程序的内部表结构
- `whole` 的部署方式
- 当前项目的 reject / cleanup / watchdog 具体实现策略

这些内容分别落在：

- [Client 实现文档](../../projects/rust-cli/network.md)
- [Server 实现文档](../../projects/server/network.md)

## 文档索引

- [transport](transport.md)
- [client-gateway](client-gateway.md)
- [gateway-storer](gateway-storer.md)
- [auth-routing](auth-routing.md)
- [data-plane](data-plane.md)

## 图示

- [model-topology.svg](./model-topology.svg)
- [网盘结构模型.jpeg](./网盘结构模型.jpeg)

这两张图属于文档资产，只表达当前拓扑，不含历史协议。

## 协议主模型

主链固定为：

```text
client <-> gateway <-> storer
```

在这条主链上，gateway 的协议角色固定为混合模型：

- 控制面
  - `AuthStart / AuthFinish / SessionOpen / SessionPause / SessionResume / CompactRenegotiate / ConnHeartbeat`
- 共享数据面代理
  - `SessionDescribe / ReadAt / WriteAt`
- 生命周期 notice 桥接
  - `SessionDataChangedNotice / SessionCloseNotice`

这三个面共存，但职责分界要清楚：

- 控制面职责继续留在 gateway
- `SessionDescribe / ReadAt / WriteAt` 不在 gateway 上再生第二套业务 body 语义
- `SessionDataChangedNotice / SessionCloseNotice` 允许经中间层桥接，必要时也允许由中间层在故障路径中合成

协议层只承认三类业务对象：

- `connection`
  - 由一条完成 bootstrap 的 transport 连接隐式表示
- `auth_id`
  - `client-gateway` 接口上的显式授权对象
- `session_id`
  - 已打开会话的显式标识

`disk_id` 不是 transport 头字段：

- 在 `client-gateway` 上，它出现在 `AuthStart` 请求体中
- 在 `gateway-storer` 上，它出现在 `StorerRegister` 请求体中

`auth_id` 不是通用头字段：

- 它只出现在 `SessionOpen` 请求体中

`session_id` 是通用头字段：

- 只对已打开 session 的命令生效

## 主链与并发约束

在 `client-gateway` 接口，链路为：

```text
TCP
  -> optional TLS (client-selected)
  -> Hello
  -> transport
  -> AuthStart / AuthFinish
  -> auth_id
  -> SessionOpen(auth_id)
  -> session_id（session 处于 Paused，compact 版本为 0）
  -> CompactRenegotiate(compact_versions)
  -> SessionResume
  -> SessionDescribe(session_id)
  -> ReadAt / WriteAt
  <- SessionDataChangedNotice
  <-> SessionCloseNotice
```

Bootstrap 规则：

- `zydn://host:port` uses plaintext TCP and then Hello.
- `zydns://host:port` performs TLS immediately after TCP and sends Hello inside the TLS stream.
- Hello request and successful response bodies are empty; TLS is never negotiated through Hello capabilities.

固定约束如下：

- 一条 connection 同时最多进行一个 auth 过程
- 一条 connection 同时最多进行一个 `SessionOpen` 过程
- auth 过程与 `SessionOpen` 过程互斥
- 同一条 connection 可以同时持有多个已签发 `auth_id`
- 同一条 connection 可以同时持有多个已打开 session
- 已打开 session 上的 `SessionDescribe / ReadAt / WriteAt` 允许并发
- 已打开 session 的并发存在，不阻止该 connection 后续再次串行发起 auth/open
- 运行中切换 compact 版本时，client 按 `SessionPause -> CompactRenegotiate -> SessionResume` 串行发送；初始打开时 session 已经是 Paused，直接发送 `CompactRenegotiate -> SessionResume`
- `CompactRenegotiate` 只允许在 Paused 状态发起

补充说明：

- `SessionDescribe / ReadAt / WriteAt` 的业务 `status_code` 与 body 语义在两条协议边上保持一致
- 当它们经过 gateway 时，gateway 只负责：
  - `request_id` 映射
  - `session_id` 映射
  - ownership 校验
- gateway 不重新定义第二套共享数据面 body 形状

## 连接层发送调度要求

协议不改 transport wire format，但连接层实现必须满足以下调度要求：

- 当前正在发送的 transport frame 不允许被打断
- 控制帧只能插到“当前 frame 完成后的下一帧选择”位置
- 控制 request、控制 response 与 `SessionCloseNotice` 必须优先于已排队的普通业务帧发送
- `ReadAt`、`WriteAt` 与 `SessionDataChangedNotice` 继续走普通发送序列
- 具体哪些 op 属于控制帧，见 [transport](transport.md)、[client-gateway](client-gateway.md) 与 [gateway-storer](gateway-storer.md)
- 若网络已经慢到单个 `64 KiB` frame 的发送时间逼近 heartbeat / watchdog 窗口，则这条链路可直接被判定为不适合继续服务

## 元数据范围

协议层的固定约定：

- `SessionOpen` 只负责打开会话；成功后 session 处于 Paused，compact 版本为 `0`
- compact 版本由 `CompactRenegotiate` 在 Paused 状态下协商；详见 [client-gateway](client-gateway.md)
- 当前协议版本为 `4`
- `SessionOpen` 不返回 metadata 语义
- `SessionDescribe(session_id)` 单独返回 session 绑定 metadata
- 当前最小 metadata 集固定为：
  - `disk_size_bytes`
  - `read_only`
  - `backend_id`

其中 `backend_id` 是 session 可见 backend 身份，只用于等值比较，不保证跨重启后保持不变。

`SessionOpen` 成功时的最小协议结果为：

- 状态 `OK`
- 响应头中的 `session_id`

当前 `SessionOpen` 成功响应体为空；协议层不定义附加负载。

## 会话暂停、恢复与压缩重协商

三个 op 只作用于已打开 session，都属于控制帧：

| 码值 | 名称 | 请求 body | 成功响应 body |
| --- | --- | --- | --- |
| `0x07` | `SessionPause` | 空 | 空 |
| `0x08` | `SessionResume` | 空 | 空 |
| `0x09` | `CompactRenegotiate` | `version_count:u8` + `compact_versions:u16[N]` | `selected_compact_version:u16` + `server_version_count:u8` + `warning:u8` + `server_compact_versions:u16[M]` |

固定语义：

- `SessionOpen` 成功后 session 处于 Paused；Paused 期间 `ReadAt` / `WriteAt` 返回 `0x1204`
- `SessionPause` 在已经准入的数据任务排空前不返回成功响应；成功响应到达后，该 session 不再接受新的数据面请求
- session 已经处于 Paused 时再次 `SessionPause` 仍然成功；Active 时 `SessionResume` 仍然成功
- `CompactRenegotiate` 只在 Paused 状态成功；Active 状态返回 `0x1205`
- `compact_versions` 的规则与旧版本协商相同：升序、去重、最多 `64` 个、必须包含 `0`；`selected_compact_version` 取双方 `>0` 版本集的最大交集，没有交集时选 `0`；双方都有 `>0` 版本但没有交集时 `warning = 1`
- 重协商成功后，该 session 后续 `ReadAt` / `WriteAt` 使用新版本编解码
- `SessionResume` 成功后 session 恢复执行 `ReadAt` / `WriteAt`

## 心跳与失效事实

当前只保留两个心跳方向：

- `client(connection) -> gateway : ConnHeartbeat`
- `gateway -> storer : LinkHeartbeat`

协议层只定义以下失效事实：

- client-gateway connection 死亡时，该 connection 下 `auth_id` 与 session 一起失效
- route connection 死亡时，该 route 下 session 一起失效
- `SessionDataChangedNotice` 是独立于 close 的 data notice
- `SessionDataChangedNotice` 到达时，目标 session 仍然有效
- `SessionCloseNotice` 是唯一的 close 语义
- `SessionCloseNotice` 可由某条协议边的任意一端主动发出
- `SessionCloseNotice` 一旦到达，目标 session 已经失效

补充说明：

- `SessionCloseNotice.reason_code` 只说明关闭事实来源
- 它不区分该 close 是对端直接产生、经中间层桥接，还是由中间层在故障路径中合成

至于：

- client 是否立即卸载盘
- connection 是否立刻关闭
- gateway 如何清理内部表
- storer watchdog 超时后是否退出

都由具体实现文档定义，不在本目录定义。
