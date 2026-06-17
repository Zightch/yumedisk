# 连接层控制包优先发送草案

## 0. 背景

这一轮连接层检查里，已经确认当前实现存在这样一条退化路径：

- 心跳包和业务 `ReadAt` / `WriteAt` 共用同一条发送路径
- 客户端发送侧存在固定容量的本地排队
- 在高并发读写下，业务包可能持续占满发送队列
- 心跳包无法及时入队或无法及时排到队头
- 服务端看门狗在未收到显式心跳时超时，最终直接断链

这里真正需要解决的是“本地发送队列对控制面的挤占”，而不是“如何在极差网络上勉强保活”。

本草案先固定一个前提：

- 如果链路已经差到单个 `64 KiB` transport frame 的发送都能拖到接近甚至超过心跳超时窗口，那么这条链路本身就不再适合继续承载网盘服务
- 心跳机制不负责拯救这种链路
- 在这种情况下，直接判连接不可服务是正确行为

因此，本方案的目标不是“让心跳在任何网络条件下都能最终送达”，而是：

- 在网络本身仍然健康、单帧发送本应很快完成的前提下
- 避免控制包被本地普通业务队列长期饿死

## 1. 作用域

本草案只讨论连接层发送调度，不改 transport frame 语义。

当前首版作用域建议收敛为：

- `windows/network-core/src/transport_client.rs`
- `windows/network-core/src/gateway_connection.rs`
- `server/internal/gateway/storer/rpc_client.go`

也就是：

- `client -> gateway` 这一跳
- `ConnHeartbeat`、认证、会话建立这一类控制帧的发送优先级
- 接受侧对控制帧响应时的发送优先级
- `gateway -> storer` 这一跳
- `LinkHeartbeat` 与 `SessionCloseNotice` 这类控制帧的发送优先级
- 接受侧对 `LinkHeartbeat` 响应时的发送优先级

## 2. 目标

本方案需要满足以下目标：

- 不改变 transport 帧颗粒与 wire format
- 不打断当前正在发送的 frame
- 让控制帧在“当前 frame 发送完成后”优先于普通业务帧发送
- 不开放任意业务包插队能力
- 不引入无界控制队列增长
- 不破坏现有基于 `request_id` 的复用语义

更具体地说，目标语义应当是：

- 正在写的 frame 继续完整写完
- 下一帧优先发控制帧
- 普通业务包继续保持 FIFO
- 接受侧针对控制帧产生的响应，也必须按控制帧优先级发送

## 3. 非目标

这一版明确不以以下事项为目标：

- 不为极差网络环境保活
- 不允许半帧抢占
- 不把任意业务请求变成可插队请求
- 不在这一版里重写服务端 `read -> handle -> write` 的串行处理模型
- 不在这一版里引入多级复杂调度器

换句话说，这一版只解决“发送侧队列饥饿”，不解决“接收侧或处理侧被慢请求堵住”的问题。

## 4. 设计判断

### 4.1 不建议做泛用 `SendNow`

如果把 `SendNow` 设计成“任意包都可以整体前插”，会有几个问题：

- 业务状态顺序更难推导
- 后续容易被误用于 `auth/open/read/write/close` 等普通请求
- 调试时很难快速判断请求顺序是否仍然符合调用侧预期

因此，本方案不建议提供一个面向任意调用方的泛用插队接口。

更合理的收窄方式是：

- 只提供“控制包优先发送”
- 只允许连接层内部少数控制路径使用

### 4.2 不建议真的做“整队后移”

从语义上说，“把心跳排在正在发送包之后，其他队列元素全部后移”是正确方向，但实现上不建议真的搬移整个队列。

原因很直接：

- 真实搬移会增加锁和内存操作复杂度
- 普通队列长度较大时，插队成本不稳定
- writer 侧其实只需要知道“下一次先取控制包还是普通包”

因此，实现上更适合使用“双队列优先级选择”，而不是“单队列整体搬移”。

## 5. 建议方案

### 5.1 双队列模型

发送侧从单一 `outgoing queue` 调整为：

- `urgent queue`
- `normal queue`

writer loop 的发送顺序固定为：

1. 如果 `urgent queue` 非空，先取 `urgent`
2. 否则再取 `normal`

这个模型天然满足以下语义：

- 当前 frame 不会被打断
- 当前 frame 完成后，控制包优先发送
- 普通业务包之间仍保持 FIFO

### 5.2 `urgent queue` 只给控制帧

这里需要把“控制帧”的定义写窄，不按“谁发送”区分，而按“帧类别”区分。

首版建议控制帧扩成“保活 + 认证 + 会话建立 + 会话终止”这组短控制帧：

- `ConnHeartbeat` request
- `ConnHeartbeat` response
- `AuthStart` request
- `AuthStart` response
- `AuthFinish` request
- `AuthFinish` response
- `SessionOpen` request
- `SessionOpen` response
- `SessionDescribe` request
- `SessionDescribe` response
- `SessionCloseNotice`
- `LinkHeartbeat` request
- `LinkHeartbeat` response

首版不建议把以下内容放进 `urgent queue`：

- `ReadAt`
- `WriteAt`
- `SessionDataChangedNotice`

原因是这些帧虽然有各自的时序要求，但本质上仍属于普通业务面或非终止型通知面，不应共享“抢占普通队列”的权限。

换句话说，当前分类原则应当是：

- 只有保活、认证、会话建立、会话终止这组控制帧进入 `urgent queue`
- 除控制帧外，其他 outbound frame 一律进入 `normal queue`

### 5.3 接受侧对控制帧的响应也必须走优先发送

只让“主动发起的 heartbeat request”走优先队列还不够。

如果接受侧本身也处于高并发状态，那么即便它已经及时读到了控制帧：

- 响应仍然可能因为发送侧排队而延后
- 或者在存在发送队列的实现里，迟迟没有机会进入队列

因此需要固定一条对称规则：

- 发送控制请求时，走 `urgent queue`
- 接受控制请求后，生成的控制响应也走 `urgent queue`

这个规则必须按“控制帧类别”生效，而不是只在某一个调用点硬编码“心跳发送时优先”。

也就是说，下面这些响应都应自动继承 urgent 发送语义：

- `ConnHeartbeat` response
- `AuthStart` response
- `AuthFinish` response
- `SessionOpen` response
- `SessionDescribe` response

### 5.4 `SessionCloseNotice` 应视为终止型控制帧

`SessionCloseNotice` 不应当排在前面的 `ReadAt` / `WriteAt` 后面等待自然出队。

原因不是“它比 I/O 更重要”这么简单，而是当前协议本身已经把它定义成终止事实：

- `SessionCloseNotice` 一旦送达，目标 session 已经失效
- 协议层不承诺 graceful close
- 如果发送方希望等待本地在途 I/O 完成，再决定是否关闭，责任在发送方本地，而不是在协议层靠排队顺序表达

因此，正确的边界应当是：

- 在决定“现在发送 `SessionCloseNotice`”之前，调用方自己决定是否要先等待本地 I/O
- 一旦决定发出 `SessionCloseNotice`，它就应被视为终止型控制帧，进入 `urgent queue`

也就是说，`SessionCloseNotice` 的语义不是：

- “请你在处理完我前面的读写后再关闭”

而是：

- “这个 session 现在已经无效了，我正在把这个失效事实尽快通知给你”

### 5.5 `SessionCloseNotice` 入队后的本地处置

如果 `SessionCloseNotice` 抢占发送，还要补一条本地会话规则，否则同 session 的旧读写仍可能留在普通队列尾部。

建议固定如下：

- 某个 session 一旦进入 `closing`
- 新的同 session `ReadAt` / `WriteAt` 不再允许入队
- 已经在本地普通队列里、但尚未实际发出的同 session 业务帧，应尽量本地失败返回，而不是继续发到对端

这里建议区分三类状态：

- 已经发到 wire 上的请求
  - 允许继续自然完成
- 已经进入对端同步处理链路的请求
  - 允许继续自然完成
- 还停留在本地普通发送队列中的请求
  - 应优先本地取消/失败

这样做和当前协议语义一致：

- 已进入处理链路的请求可以自然完成
- 关闭后的后续请求不需要继续被发送

如果首版实现暂时做不到“按 session 清除普通队列中的旧帧”，那么这些旧帧晚一点发到对端后返回 `SessionUnavailable`，在功能上仍是可接受的；但长期看，更好的实现仍然是本地尽早失败，避免无意义流量和噪音错误。

### 5.6 当前发送中的 frame 不抢占

transport 帧颗粒语义不能变，因此需要明确：

- writer 一旦开始发送某个 frame，必须完整发完
- `urgent` 只能插入到“下一帧选择”阶段
- 不允许中途打断 header 或 payload

这既符合现有协议边界，也能避免半帧破坏 transport 解码。

## 6. API 建议

建议不要暴露名为 `SendNow` 的宽泛接口，而是收敛成更明确的控制帧 API。

可选命名方向：

- `send_urgent_control(payload)`
- `send_control_payload(payload)`
- `send_priority_payload(payload)`

如果希望保留 “Now” 的表达，也建议只在注释或内部命名层面使用，不建议把公开 API 命名成一个容易被误用的泛义词。

首版建议接口分层如下：

- 普通路径：
  - `send_payload(payload)`
- 控制路径：
  - `send_urgent_control_frame(payload)`

调用约束：

- `send_payload` 供现有业务请求继续使用
- `send_urgent_control_frame` 仅允许保活、认证、会话建立、会话终止这组控制帧路径使用
- 接受侧在生成控制响应时，也必须走 `send_urgent_control_frame`

## 7. 心跳队列的合并语义

对 heartbeat 来说，最重要的不是“累计排队发送多颗心跳”，而是“尽快发出最近一次心跳”。

因此 `urgent queue` 不一定需要和普通队列一样支持长队列累积。

首版可以考虑两种实现方向：

### 方案 A：`urgent queue` 仍为小 FIFO

优点：

- 结构直观
- 后续若加入别的控制包，容易扩展

缺点：

- 如果 heartbeat 触发频率高于发送频率，可能在 `urgent` 内部积压多颗等价心跳

### 方案 B：heartbeat 单槽位合并

优点：

- 更符合 heartbeat 的业务语义
- 不会因为重复排队多颗心跳而放大控制面流量

缺点：

- 需要把“心跳”和“其他 urgent 控制包”区分对待

当前更建议首版先做方案 A，但把容量收紧，并在文档里保留“后续允许 heartbeat 合并”的演进空间。

## 8. 与当前实现的关系

当前客户端发送侧已经具备单独 writer 线程和本地排队能力，因此这次改动不需要重写整体连接模型，只需要调整 writer 前的调度结构。

也就是说，这一版应尽量保持以下部分不变：

- transport frame 编解码逻辑
- 读线程与写线程的基本分工
- `GatewayConnection` 的 pending request 映射
- `request_id` 对应关系

变化点应当只集中在：

- writer command 的类型
- writer loop 的取包顺序
- 控制请求发送接口从普通发送切到 urgent 发送
- 控制响应发送接口从普通发送切到 urgent 发送
- 控制帧分类逻辑从“仅 heartbeat”扩成“保活、认证、会话建立、会话终止”
- `SessionCloseNotice` 入队后，同 session 普通帧的本地处置

## 9. 限制与边界

这个方案必须明确自己的边界。

### 9.1 能解决什么

它能解决的是：

- 本地普通发送队列长期占满
- 导致控制请求迟迟无法排到发送机会
- 导致接受侧的控制响应迟迟无法排到发送机会
- 导致关闭事实迟迟无法传播，session 长时间停留在“本地已关闭、对端未感知”的拖尾状态

这是一种纯发送侧调度问题。

### 9.2 解决不了什么

它解决不了的是：

- 对端已经被慢业务处理卡住，迟迟不读下一帧
- 单个业务请求处理时间本身接近或超过心跳窗口
- 网络本身慢到连单个 `64 KiB` frame 都发不动

因此，即使发送侧引入 urgent control，以下结论仍然成立：

- 服务端单连接上的慢请求仍可能导致心跳超时
- 如果后续联调中发现主要问题来自“接收侧/处理侧阻塞”，还需要进一步处理服务端 runtime 模型

## 10. 首版落地建议

建议把这一版压成一个很窄的 P0：

### P0. 连接层控制帧优先发送

- `TransportClient` 从单普通队列改成 `urgent + normal`
- writer loop 固定先取 `urgent`
- `GatewayConnection` 的 `ConnHeartbeat`、认证、会话建立 request 改走 urgent 发送
- 接受侧生成的 `ConnHeartbeat`、认证、会话建立 response 也必须走 urgent 发送
- `SessionCloseNotice` 改走 urgent 发送
- gateway-storer 侧 `LinkHeartbeat` request 改走 urgent 发送
- 接受侧生成的 `LinkHeartbeat` response 也必须走 urgent 发送
- session 进入 `closing` 后，不再接受新的同 session `ReadAt` / `WriteAt`
- 其他现有请求路径保持不变

### P1. 补回归测试

至少覆盖以下场景：

- 普通业务发送顺序保持 FIFO
- 有业务排队时，控制请求能在当前 frame 后优先发出
- 有业务排队时，控制响应也能在当前 frame 后优先发出
- 当前正在发送 frame 时，控制帧不会破坏半帧语义
- `AuthStart/AuthFinish/SessionOpen/SessionDescribe` 均命中 urgent 分类
- `LinkHeartbeat` request/response 命中 urgent 分类
- `SessionCloseNotice` 命中 urgent 分类
- `SessionCloseNotice` 入队后，同 session 新读写被本地拒绝
- 如实现支持按 session 清队，则验证同 session 未发出业务帧被本地失败返回
- 连接关闭时，两类队列都能正确退出
- `pending_request` 行为不受影响

### P2. 再评估是否把 gateway-storer 的普通控制面也一并收进 urgent

这一版先明确把 `LinkHeartbeat` 收进 urgent。

后续再单独评估是否需要把 gateway-storer 这条边上的其他控制面继续扩大，而不是在这一版里顺手扩张全部范围。

## 11. 当前建议结论

当前可以先固定以下设计口径：

- 接受“烂网不保活”的前提
- 不改变 transport frame 颗粒与 wire 语义
- 不做泛用 `SendNow`
- 做“控制帧优先发送”，而不是“任意包插队”
- 不做真实整队后移，实现上采用 `urgent + normal` 双队列
- 当前正在发送的 frame 不抢占
- 控制请求和控制响应都进入 `urgent queue`
- 控制帧范围定义为：保活、认证、会话建立、会话终止
- 除上述控制帧外，其他业务帧一律进入 `normal queue`
- `SessionCloseNotice` 视为终止型控制帧，不表达 graceful drain
- 如果调用方要等待本地在途 I/O 结束，必须在发出 `SessionCloseNotice` 之前自己完成等待

如果后续要继续推进实现，这份草案对应的最小变更集应当是：

- `TransportClient` 新增控制面优先发送能力
- `GatewayConnection` heartbeat、auth、open、describe request 改走控制面优先路径
- 接受侧生成的 heartbeat、auth、open、describe response 也改走控制面优先路径
- `SessionCloseNotice` 改走控制面优先路径
- session 进入 closing 后，本地拒绝新的同 session 读写；如可行，再补未发出旧帧的本地清除
- 补足发送顺序与关闭行为的回归测试
