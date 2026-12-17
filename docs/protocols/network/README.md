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
- Active 会话允许并发执行 `SessionDescribe / ReadAt / WriteAt`
- 已打开 session 的并发存在，不阻止该 connection 后续再次串行发起 auth/open
- 每个 session 独立遵守[会话状态机](#会话状态机)，一个 session 的暂停不得阻塞其他 session 的读写、控制请求或连接心跳

补充说明：

- `SessionDescribe / ReadAt / WriteAt` 的业务 `status_code` 与 body 语义在两条协议边上保持一致
- gateway 负责映射 `request_id / session_id`、校验 ownership，并在两跳之间保持[读写排空顺序](data-plane.md#读写排空顺序)
- gateway 不重新定义第二套共享数据面 body 形状

## 连接层发送调度

各协议边上的控制帧清单见 [client-gateway](client-gateway.md#连接层控制调度) 与 [gateway-storer](gateway-storer.md#连接层控制调度)。

控制帧可以在当前帧发送完成后优先发送。优先级必须服从同一 session 的以下顺序。

- `SessionPause` 请求必须排在暂停前的所有读写请求之后。
- `SessionPause` 成功响应必须排在这些请求的全部响应之后。
- `SessionCloseNotice` 可以打断排空，无须等待上述请求或响应。

`ReadAt`、`WriteAt` 和 `SessionDataChangedNotice` 走普通发送序列。

协议不改 transport wire format。连接层队列与发送调度的实现策略见 [server 网络实现](../../projects/server/network.md#当前连接层发送优先级约定)。

## 会话状态机

两跳独立遵守同一状态机。发起方按请求和确认推进状态，接收方按本跳收到请求时的状态检查准入。各端不要求同时转换状态。状态名不占用线上字段。

| 当前状态 | 事件 | 结果 |
| --- | --- | --- |
| 未打开 | `SessionOpen` 成功 | Paused，compact 版本为 `0`，无在途读写 |
| Active | 开始 `SessionPause` | Pausing，停止新读写准入，继续完成已有读写 |
| Pausing | 收到有效 PauseAck 且本地旧读写全部结算 | Paused |
| Paused | 收到 `SessionPause` | 会话损坏，进入 Closed |
| Paused | `CompactRenegotiate` 成功 | 提交选定版本，保持 Paused |
| Paused | 开始 `SessionResume` | Resuming，继续禁止新读写 |
| Resuming | 收到有效 ResumeAck | Active，允许按已提交版本读写 |
| Active | 收到 `SessionResume` | 会话损坏，进入 Closed |
| 任意未关闭状态 | 发起或收到 Close，或所属连接失效 | Closed，终止所有等待，禁止重新激活 |

PauseAck 和 ResumeAck 分别指 `SessionPause` 和 `SessionResume` 的成功响应。两者复用原有操作码。错误响应不能作为成功确认。

接收方按收到请求的顺序检查状态。只有 Active 可以接受 Pause，只有 Paused 可以接受 Resume。接收方接受请求后分别进入 Pausing 或 Resuming，发出成功响应后分别进入 Paused 或 Active。首次 Open 产生的 Paused 与暂停成功后的 Paused 遵守相同规则。

Paused 时收到 Pause 或 Active 时收到 Resume，均视为会话损坏，即使换用新的 `request_id` 也一样。接收方立即终止该会话的等待，发送 [SessionCloseNotice](data-plane.md#sessionclosenotice)（`reason_code = 6`），不得返回成功确认。其他会话和共享连接继续工作。

### 控制事务

- 初次打开依次执行 `CompactRenegotiate → SessionResume`。client 再通过 [SessionDescribe](data-plane.md#sessiondescribe) 取得 metadata，随后才可读写。
- 运行中切换版本依次执行 `SessionPause → CompactRenegotiate → SessionResume`。每一步完成后才能发起下一步。同一 session 同时只允许一轮控制事务，禁止其他暂停、协商或恢复请求穿插。
- `SessionPause` 从开始排空到等待 PauseAck 均无超时。两跳都不得用通用控制超时终止暂停。即使仅缺最后一个响应或 PauseAck，也允许持续等待。心跳成功不能代替任何应答。
- client 对 `CompactRenegotiate` 和 `SessionResume` 各自从发出请求起等待响应，预算各为 5 秒。控制失败不能作为开放读写的依据。若超时或无法确认对端状态，停止使用该会话并关闭它。
- Close 可打断任何一步，无须等待对端确认。迟到的应答不得恢复读写、提交版本或触发补偿 Resume。断线恢复须重新打开会话，旧会话的应答不得影响新会话。

具体规则见[读写排空顺序](data-plane.md#读写排空顺序)、[客户端会话控制](client-gateway.md#sessionpause)和[两跳转发](gateway-storer.md#route-facing-会话控制)。

### 暂停与恢复验收场景

下列场景按单个 session 验证。涉及两跳时，分别检查每一跳实际收发的帧序列。

| 场景 | 预期结果 |
| --- | --- |
| 初次 Open 成功，尚未 Resume 就收到读写 | 拒绝并返回 `0x1204`，不得执行 |
| 首次 Open 后或 Pause 成功后，处于 Paused 又收到 Pause | 仅关闭目标会话，发送原因码为 `6` 的关闭通知，不发 PauseAck |
| Resume 成功后，处于 Active 又收到 Resume | 仅关闭目标会话，发送原因码为 `6` 的关闭通知，不发 ResumeAck |
| 读写请求先于 Pause 到达，执行晚于 Pause | 读写照常完成，成功或错误响应都先于 PauseAck |
| 旧响应已到 gateway，转发晚于上游 PauseAck | 下游先收到旧响应，再收到 PauseAck |
| 尚缺旧响应就收到 PauseAck，或确认后出现旧响应 | 立即关闭损坏的会话，其他会话仍可用 |
| 旧读响应已收到，PauseAck 到达时解码尚未结束 | 按原版本完成解码后才能切换版本 |
| 旧请求或 PauseAck 超过 5 秒未应答，连接仍有效 | 保持等待，其他会话仍可读写、暂停和恢复 |
| 同一会话同时发起两轮切换 | 线上不出现交错的控制事务 |
| 新版本已提交，Resume 未确认或被拒绝 | 禁止新读写，不回退到旧版本 |
| 排空、协商或恢复期间关闭或断线 | 终止等待，迟到结果不能重新激活会话或影响新绑定 |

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
