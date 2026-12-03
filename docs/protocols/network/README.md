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

## 连接层发送调度

各协议边上的控制帧清单见 [client-gateway](client-gateway.md#连接层控制调度) 与 [gateway-storer](gateway-storer.md#连接层控制调度)。

跨边规则只有一条：若连接层实现提供 `urgent control` 发送能力，控制帧应在当前 frame 发送完成后、下一帧选择时优先于普通业务帧；主动发起的控制请求与接受侧生成的控制 response 同规则。`ReadAt`、`WriteAt`、`SessionDataChangedNotice` 走普通发送序列；`SessionCloseNotice` 是终止型控制帧，不用于表达 graceful drain。

协议不改 transport wire format。连接层队列与发送调度的实现策略见 [server 网络实现](../../projects/server/network.md#当前连接层发送优先级约定)。

## 元数据与暂停/恢复

以下语义只在对应协议边文档展开，本节只留索引：

- 当前协议版本 `5`、wire header 与操作码表：见 [client-gateway](client-gateway.md) 的「操作码」
- `SessionOpen` 成功后的初始状态（Paused、compact 版本 `0`）：见 [client-gateway](client-gateway.md#sessionopen)
- `SessionPause` / `SessionResume` / `CompactRenegotiate` 的请求/响应 body、状态码与版本选择规则：见 [client-gateway](client-gateway.md#sessionpause)、[SessionResume](client-gateway.md#sessionresume)、[CompactRenegotiate](client-gateway.md#compactrenegotiate)
- `SessionDescribe` 返回的最小 metadata 集与 `backend_id` 语义：见 [data-plane](data-plane.md#sessiondescribe)

跨边固定事实只有两条：

- `SessionOpen` 只负责打开会话，不返回 metadata；metadata 一律由 `SessionDescribe` 单独返回
- `CompactRenegotiate` 只在 Paused 状态发起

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
