# Todo：控制处理与数据处理分流、两级异步流水线

> 状态：当前活跃待办
>
> 范围：`client <-> gateway`、`gateway <-> storer` 两条网络边，以及 `whole` 模式中复用的 client runtime。
>
> 协议基线：不改变现有业务帧格式、frame 边界、request/response 配对规则和 urgent control 的发送优先级语义。

## 1. 目标要求

### 1.1 需要解决的问题

当前链路已经满足“当前帧一旦开始发送就必须完整发送，紧急帧不能插入当前帧”的完整性要求。这个条件必须继续保持。

当前真正的问题不是单个 `64KiB` frame 的发送时间，而是控制帧在以下阶段被业务路径长期挡住：

- socket reader 等待普通数据发送队列清空，迟迟不读取 socket；
- reader 读取一个数据帧后同步等待数据业务 handler 返回；
- handler 内部同步等待磁盘 I/O、上游 RPC 或其他网络写入；
- notice 转发回调同步等待另一条连接的 writer 实际写完；
- response writer 的当前数据帧阻塞时，后续 urgent frame 只能等待，但 reader 或业务 handler 也被同步等待链阻塞；
- 数据处理完成回调同步发送 `SessionDataChangedNotice`，反向占住当前数据请求的 handler。

目标是让 heartbeat、auth/open 状态控制和 session 生命周期控制不再依赖数据帧业务处理完成，避免控制面因数据面负载而饥饿。

### 1.2 不可改变的传输条件

以下条件是硬约束，不属于本次重构的可选项：

1. 一个 frame 的长度头和 payload 必须连续完整发送。
2. 紧急 frame 不能打断正在发送的 frame。
3. urgent 只影响“当前 frame 完成后选择下一帧”的本地发送顺序。
4. `ReadAt`、`WriteAt` 的业务 body、压缩码、`60KiB raw` 上限和 response status 语义不变。
5. request/response 仍通过 `request_id` 配对；response 可以乱序返回。
6. notice 仍是单向消息，不增加 response，不把 notice 改造成 RPC。
7. TCP 仍然是一条有序字节流；不能假设控制帧可以在字节层越过它前面的数据帧。

因此，本次目标是拆开处理和调度，不是实现 frame 内部抢占，也不是修改 wire format。

### 1.3 目标运行时结构

每条业务连接最终应收敛为以下结构：

```text
                    +----------------------+
TCP socket -------->|  reader / framer     |
                    |  只读取完整 frame    |
                    +----------+-----------+
                               |
                    +----------v-----------+
                    |  classifier          |
                    |  header 校验与分流   |
                    +------+-----------+---+
                           |           |
              +------------v--+   +----v-------------+
              | control lane  |   | bounded data lane |
              | heartbeat     |   | 两级异步流水线    |
              | auth/open     |   | ReadAt/WriteAt   |
              | close/barrier |   +----+-------------+
              +-------+-------+        |
                      |                |
                      +-------+--------+
                              v
                    +----------------------+
                    | single physical     |
                    | writer              |
                    | urgent > normal     |
                    +----------------------+
```

这里的 `single physical writer` 只负责帧完整发送和下一帧选择，不负责等待业务 handler，也不负责同步执行外部回调。

### 1.4 控制面目标

控制面需要满足：

- `ConnHeartbeat` 和 `LinkHeartbeat` 具有独立的快速处理路径；
- heartbeat handler 只做协议校验、watchdog 标记和 response 生成，不等待数据业务、磁盘 I/O、notice 转发或其他连接；
- 控制 response 进入 urgent writer 后，控制 handler 不等待物理写完成；
- `AuthStart`、`AuthFinish`、`SessionOpen` 保持协议要求的互斥语义；
- 已打开 session 的 `SessionDescribe`、`ReadAt`、`WriteAt` 不被 auth/open lane 阻塞；
- `SessionCloseNotice` 是终止型控制消息，必须作为生命周期 barrier 处理，不能让后续数据操作越过 close；
- 连接关闭、协议错误和 watchdog 超时可以取消或收束所有控制任务和数据任务。

控制面不是“一把大锁”。目标控制模型是：

```text
heartbeat fast lane       可与其他业务并行

auth/open lifecycle lane  auth/auth、open/open、auth/open 互斥

session close barrier     关闭目标 session 前后有明确边界

session describe          读取稳定状态，不占用 heartbeat lane
```

### 1.5 数据面目标

数据处理先只做两级，限制并发规模，避免直接引入无界 worker pool：

```text
第一级：接收并准入数据请求
        - 完整读取 frame
        - 校验 header/body
        - 放入有界 data pipeline

第二级：异步执行数据业务
        - ReadAt / WriteAt 进入磁盘或上游 I/O
        - 生成 response
        - response 交给独立 writer
```

目标行为：

- 一个数据帧正在写盘时，下一帧可以继续被 reader 接收并进入有限的在途窗口；
- 一个 `ReadAt` response 正在发送时，下一个 `ReadAt` 可以开始读盘；
- 数据 worker 的数量和每条连接的在途请求数有明确上限，不能无限积压内存；
- response 仍由唯一 writer 发送，但业务 handler 不等待 response 物理写完；
- 同一个连接上的不同 session 可以并发；
- 同一个 session 需要保留必要的读写顺序，不能因为并发而让后到的 read 越过前面的 write。

初始实现建议把每条连接的数据在途预算固定为两个请求：一个正在执行或等待 response writer，一个可以被接收和排队。这个数量应先作为内部常量，通过测试验证后再决定是否需要配置化。

### 1.6 通知和跨连接回调目标

以下通知不得继续占用接收连接的 reader 或数据 handler：

- storer -> gateway 的 `SessionDataChangedNotice`；
- storer -> gateway 的 `SessionCloseNotice`；
- gateway -> client 的 notice bridge；
- whole -> client 的 notice 发送；
- `SessionService.Write` 完成后触发的 RO session data changed fanout。

通知应当进入独立、有限的 notice worker 或 notice queue。通知是异步事实传播，不应成为写请求完成的同步前置条件。

需要保留的语义：

- `SessionCloseNotice` 不能被同一 session 的后续 data notice 越过；
- `SessionDataChangedNotice` 可以按目标 session 合并重复事件，但不能把 close 合并掉；
- 目标 connection 或 session 已不存在时，通知按现有幂等规则丢弃；
- notice writer 失败应进入连接收束路径，不反向阻塞其他连接的 heartbeat reader。

### 1.7 完成判定

实现完成前，至少满足以下验收条件：

- 数据 handler 阻塞时，heartbeat 仍能被 reader 读取、独立处理并生成 response；
- 数据 response writer 阻塞时，控制 handler 仍能被调度，urgent response 进入 urgent 队列；
- 当前数据 frame 仍然完整发送，urgent frame 只在下一帧选择时插队；
- storer notice 转发被阻塞时，gateway 仍能继续读取 storer heartbeat response；
- storer 的 RW 写入触发 RO notice 时，RO notice 发送阻塞不会占住 RW heartbeat handler；
- 两个数据在途请求能形成流水线，第二个请求不必等待第一个 response 物理发送完成；
- auth/open 的互斥测试、session close barrier 测试和连接关闭收束测试通过；
- data queue 满时有界反压生效，不能因为普通数据队列满而永久阻止控制路径；
- 所有新增 worker、队列和等待点都有确定性的 stop/cancel/close 路径。

## 2. 当前现状

### 2.1 协议和发送优先级基线

当前协议文档已经明确：

- transport 提供完整 frame 的读取和发送；
- transport 支持全双工并发收发；
- response 允许乱序返回，业务层通过 `request_id` 配对；
- urgent control 只改变下一帧选择，不改变 frame 颗粒；
- `AuthStart`、`AuthFinish`、`SessionOpen`、`SessionDescribe`、heartbeat response 和 close notice 属于控制发送范围；
- `ReadAt`、`WriteAt`、`SessionDataChangedNotice` 继续走普通发送序列。

对应正式协议文档：

- [Transport](../protocols/network/transport.md)
- [Client-Gateway](../protocols/network/client-gateway.md)
- [Gateway-Storer](../protocols/network/gateway-storer.md)
- [Data Plane](../protocols/network/data-plane.md)

当前连接层已经有 urgent/normal 双队列。问题在于优先级只覆盖了“队列选择”这一层，没有覆盖 reader、业务 handler、跨连接回调和 writer 等待关系。

### 2.2 Rust transport 现状

`windows/network-core/src/transport_client.rs` 已将 socket 读取机会从出站队列收束中拆出：

```text
write at most one complete frame
read socket once
repeat
```

关键行为：

- `send_payload` 和 `send_urgent_control` 进入不同队列；
- `try_recv_next` 会优先取 urgent；
- 当前 frame 的写入不可中断；
- 只有清空当前可见出站队列后，I/O loop 才进入 socket read；
- 出站普通帧持续到达时，入站 response 可能长期得不到读取机会。

这对应当前已加入的故意失败复现测试：

`windows/network-core/src/transport_client.rs` 中的
`transport_client_does_not_starve_inbound_response_behind_queued_normal_frame`。

该回归测试现在验证修复后的行为：普通发送持续积压时，入站 response 仍能获得读取机会；当前 frame 仍然不可中断。

Rust 业务层的 `GatewayConnection::start_receive_loop` 已独立接收入站 payload，notice callback 也已移出 receive loop；response 配对不再等待 notice callback。notice worker 会在断线后停止派发尚未执行的队列项，并把 callback panic 纳入统一 disconnect；已经开始执行的外部 callback 仍只能等待其自身返回。

### 2.3 Go transport runtime 现状

`server/internal/transport/runtime.go` 当前结构是：

```text
ReadFrame -> classify
  -> heartbeat lane
  -> lifecycle lane
  -> bounded data admission -> two data workers
all responses -> single PriorityWriter
```

数据 handler、磁盘 I/O、远端 RPC 和 response 物理写不会再直接阻止 reader 读取同一连接上的 heartbeat。当前仍需注意：data admission 窗口耗尽时会对数据施加有界背压；已经排在 TCP 字节流前面的数据 frame 不能被控制 frame 在字节层越过。

仍需补齐主动取消和未完成 data request 的 response 丢弃语义。

历史串行结构曾被以下动作阻止：

- `ReadAt` 或 `WriteAt` 的磁盘 I/O；
- gateway 到 storer 的同步 round trip；
- response 写入等待；
- 业务 handler 中的同步回调；
- notice 转发时等待另一条连接的实际写入。

当前回归测试位于：

`server/internal/transport/runtime_test.go` 的
`TestRuntimeDoesNotStarveHeartbeatBehindBlockedDataHandler`。

该测试阻塞一个数据 handler，再注入 heartbeat，验证 heartbeat handler 可以独立进入。

### 2.4 Go PriorityWriter 现状

`server/internal/transport/priority_writer.go` 已有：

- `urgent` 与 `normal` 两条队列；
- urgent 队列容量 `16`；
- normal 队列容量 `64`；
- writer worker 在下一帧选择时优先 urgent；
- `WriteResponsePayload` 按 opcode 自动把 heartbeat、控制 response 和 close notice 分类为 urgent。

`enqueue` 现在只等待输出队列预算，不等待 request 的物理 `WriteFrame` 完成；当前 frame 仍由唯一 writer 完整发送。heartbeat 有独立保留槽。

异步 notice 使用非阻塞准入；普通或 urgent notice 队列满时，调用方立即收到错误并收束目标连接，不把队列背压传回 reader 或 Core fanout worker。`PriorityWriter.Close` 会关闭底层连接，打断正在进行的物理写。

### 2.5 Gateway-Storer 读取路径现状

`server/internal/gateway/storer/link_runtime.go` 的 `serveFrames` 仍由一个 reader 负责 frame 读取和响应配对，但 notice 只做校验、复制和入有界 queue；实际 registry callback 由独立 notice worker 执行。

1. 读取 storer frame；
2. 识别 notice 或 response；
3. notice 入有界 queue，response 立即交 pending waiter；
4. 继续读取下一帧。

notice worker 最终可能调用：

```text
gateway storer serveFrames
  -> Registry.NotifyRouteSessionDataChanged/Closed
  -> gateway client Handler
  -> client runtime.WritePayload/WriteUrgentControl
  -> PriorityWriter 非阻塞准入或收束目标连接
```

client 侧发送队列或物理写阻塞时，gateway storer reader 仍继续读取已经到达 socket 的 `LinkHeartbeat` response。close notice worker 在 reader 结束后会被显式收束。

### 2.6 Storer 数据处理和通知现状

storer 侧 `server/internal/storer/gateway/link/runtime.go` 使用通用 `transport.Runtime`，其 data handler 仍同步执行：

- `SessionService.Read`；
- `SessionService.Write`；
- 磁盘 backend 访问。

因此 Gateway 发出的 `LinkHeartbeat` 现在由独立 heartbeat lane 处理，不再排在 storer 的数据业务 handler 后面；底层 storage 读写本身仍需要更细粒度的顺序和取消测试。

此外，写入提交后的通知链现在为异步 worker：

```text
SessionService.Write
  -> writeCommittedHook
  -> Core.handleRWWriteCommitted
  -> 遍历 RO session
  -> RO LinkRuntime.NotifySessionDataChanged
  -> runtime.TryWritePayload
```

该链路不再同步发生在当前 `WriteAt` handler 内。RO 链路通知队列满时只收束目标连接，不占住 RW data worker 或 heartbeat lane。

`whole` 模式复用同一 client runtime；本地写入完成后经过独立 data-changed worker，notice 使用非阻塞输出准入，不占用当前 client connection 的 reader 或 data handler。

### 2.7 当前协议互斥事实

协议已经规定：

- 一条 connection 同时最多一个 auth 过程在飞；
- 一条 connection 同时最多一个 `SessionOpen` 过程在飞；
- auth 与 open 过程互斥；
- 已签发 `auth_id` 可以并存；
- 已打开 session 可以并存；
- 已打开 session 的 `SessionDescribe`、`ReadAt`、`WriteAt` 不受 auth/open lane 互斥影响；
- response 通过 `request_id` 配对，因此不要求 response 按请求顺序发送。

后续并行化必须以这些协议事实为边界，不能简单把所有控制请求丢进同一个无序 worker pool。

### 2.8 当前改动和测试状态

初始基线中的两个饥饿复现测试已与设计文档一起提交。第一阶段实现已经在此基础上落地，当前状态如下：

- Rust `TransportClient` 每轮最多发送一个完整 frame，然后重新获得 socket read 机会；heartbeat 另有保留发送槽。
- Go `transport.Runtime` 已拆出 heartbeat、lifecycle 和 bounded data lane；data scheduler 当前最多两个执行 worker，并保留固定大小的 admission backlog，连续 read 可并行、同一 session 的 write 按序执行。
- Go `PriorityWriter` 已将队列准入与物理写完成解耦，并为 heartbeat 保留独立槽位；当前 frame 仍由唯一 writer 完整发送。
- Go runtime 已加入 session close barrier，阻止 close 之后的数据请求越过生命周期边界。
- gateway-storer reader 的 notice callback 已移入独立有界 worker；队列满时连接收束，避免 reader 无限等待。
- storer RW 写完成后的 RO data-changed fanout 已改为单槽合并唤醒的异步 worker。
- Rust GatewayConnection 的 notice callback 已移出 receive loop，response 配对不再等待 notice handler。
- whole LocalAdapter 与远端 storer link handler 已共享 session error 到 protocol status 的映射；两者的生命周期和 remote proxy 边界仍保持独立。
- transport 已增加约 `3Mbps`、接近 `64KiB` response 的受控带宽回归测试。

新增的确定性测试覆盖：阻塞数据 handler 时 heartbeat 仍被处理、前一个 response 物理写阻塞时第二个数据帧仍能进入流水线、满 urgent 队列时 heartbeat 仍可入队、gateway-storer notice handler 阻塞时 heartbeat response 仍能完成，以及 Rust 断线后丢弃未派发 notice。

底层 file backend 已有并行 read、互斥 write、close 等待在途 I/O、context-aware handle 取消和取消锁等待的确定性测试；storer link 也已验证写入业务回调阻塞时 heartbeat 仍可处理。端到端 whole/Gateway parity 和 admission backlog 完全耗尽时的 loopback TCP 验收也已完成；data request 的 context 取消、remote pending waiter 收束和 close 后 response 丢弃已有确定性测试。仍未完成的是普通 `os.File` syscall 的强制中断、不可取消外部 callback 的更高层隔离，以及跨连接 close 顺序和 worker 退出的更完整测试。

### 2.9 Server 复用审计

本次检查的目标是确认 `whole` 是否直接装配现有协议、transport 和 Gateway client 内核，而不是重新实现一套 client-facing server。

#### 已经正确复用的能力

- 协议字段、header 校验、request/response/notice 构造、共享 data-plane body 和压缩码都集中在 `server/internal/proto`。server 内没有发现另一套 Go wire codec；`gateway/client`、`gateway/storer`、`storer/gateway/link` 和 `storer/gateway` 都直接使用该包。
- frame 读写和 urgent 分类集中在 `server/internal/transport`。`transport.Runtime`、gateway 接收 storer 的连接、storer 主动连接 gateway 的 RPC connection 都复用 `ReadFrameInto`、`WriteFrame` 和 `PriorityWriter`。注册阶段虽然直接调用 frame 原语，但没有复制 frame 编码实现。
- Gateway client 内核集中在 `server/internal/gateway/client.Handler` 和 `gateway/client/connection`。独立 Gateway 在 `server/internal/gateway/runtime.go` 中装配一次；`whole` 在 `server/internal/storer/whole_runtime.go` 中再次装配同一个 `gatewayclient.NewHandler` 和 `ServeAcceptedClientConnection`。
- `whole` 通过特殊 backend 参数接入现有内核：`NewLocalAdapter(exports, dataPlaneConfig)` 提供本地 route/session proxy，`dataPlaneConfig` 只注入压缩开关；`embedded://whole/<disk>` 只用于标识本地 fixed route。whole 没有重新解析 client payload，也没有重新实现 auth、open、heartbeat、session ownership 或 client connection watchdog。
- `whole` 只复用自己的本地导出集合，并通过 `SetDataChangedHandler`、`SetDataChangedNotifier` 和 client notice notifier 完成装配。它不走 `StorerRegister`、外部 route connection 或 `LinkHeartbeat`，这是 whole 与 storer 两种部署形态的真实生命周期差异，不是协议重复实现。

#### 已收敛的共享应用语义

- `server/internal/storer/gateway/data_plane_semantics.go` 的 `SessionDataPlane` 现在统一承载 `SessionDescribe / ReadAt / WriteAt` 的 body 校验、`SessionService` 调用、压缩 response body、close 和 session error status 语义。
- `LocalAdapter` 与 `storer/gateway/link/data_plane_handler` 只保留 route lookup、connection/session header 和各自的 response/notice 边界；没有再各自维护一套 data-plane dispatch。
- `server/internal/gateway/storer/data_plane.go` 的职责不同：它是 Gateway 到远端 storer 的 request/response proxy，必须负责 route connection 查找、request/session 改写和 response 校验；不能把它与本地 backend 直接混成一个 handler。
- whole 不能直接复用远端 wire handler：远端 handler 依赖 storer link connection、注册后的 connection ID 和 LinkHeartbeat watchdog；whole 通过 `SessionDataPlane` 复用业务语义，再由本地 adapter 提供进程内 route/backend 边界。

#### 不应强行合并的边界

- Gateway client connection 与 gateway-storer link connection 的生命周期不同：前者承接 client auth/session，后者承接 storer register、route notice 和 request multiplexing。两者不应通过复制 client handler 的业务状态来“统一”。
- gateway-storer 的 `link_runtime.go` 需要处理 register 前状态、storer notice 和 pending response 分发；它可以复用底层 reader/classifier、physical writer 和关闭收束组件，但不能直接复用 client-facing session handler。
- Rust `windows/network-core` 与 Go `server/internal/proto` 是跨语言的两份协议实现，不属于 server 内重复代码；它们应通过协议兼容测试保持一致，不能为了“单一实现”跨语言强行抽取不可用的共享代码。

结论：当前 `whole` 已经直接复用现成的协议、transport、Gateway client 内核和共享 session data-plane 语义，生产代码没有另写一套 whole 网关。whole/独立 Gateway 的行为 parity 已有回归测试；剩余复用工作主要是两类连接 runtime 关闭语义的共同验证。

### 2.10 其他可能导致控制帧饥饿的入口

除 reader、普通数据 handler、notice bridge 和 writer 等已确认路径外，还需要单独处理以下入口：

- `server/internal/gateway/client/auth/authenticator.go` 的认证失败防暴力延迟仍在 `AuthFinish` handler 内同步执行，会阻塞该 connection 的 lifecycle lane `2..5s`。认证互斥必须保留，但当前 reader 和 heartbeat fast lane 已独立，延迟不能再阻塞 socket reader 或 heartbeat。
- `server/internal/gateway/client/session/opener.go` 的 `SessionOpen`、`SessionDescribe`、`ReadAt`、`WriteAt` 都同步调用 `RouteSessionProxy`。whole 路径会同步调用本地 `SessionService`，Gateway 路径会同步等待 storer RPC；这既阻塞数据帧读取，也可能让 open/describe 控制响应等待远端网络。
- `HandleSessionCloseNotice` 和 connection close 收束路径仍经过统一 notice 边界；远端 close notice 使用非阻塞 urgent admission，本地 whole 只执行 session close 状态切换，不等待 physical writer。后续仍需补充跨连接 close 顺序测试。
- `gateway/storer/rpc_client.go` 的 `roundTripWithPriorityContext` 现在区分“入队完成”和“response 到达”；writer 终态或 request context 取消都会主动收束 pending waiter，迟到 response 只会被丢弃。
- Rust `GatewayConnection` 的 notice worker 已在断线后停止派发排队事件，并将 callback panic 纳入 disconnect；仍需决定是否为不可取消的长时间外部 callback 增加更高层的生命周期隔离。
- route disconnect、RW committed fanout 和 session close fanout 已进入独立或有界路径；session close barrier 已补充在途 response 丢弃测试，跨连接 close 顺序和 worker 退出仍需继续扩展测试。

这些入口的共同判定标准是：控制帧是否能在“读到完整 frame 后”独立完成协议处理并进入 urgent queue，而不等待数据业务、跨连接回调、物理写完成或远端普通 RPC。

## 3. 工作内容

工作按以下顺序推进。每一项完成后都要补齐测试、文档和进度归档，再进入下一项。

### 3.1 固定并发契约和观测点

- [x] 为每种 connection 明确 reader、classifier、control worker、data worker、writer、notice worker 的所有权。
- [x] 明确每条连接的 data in-flight 上限、data queue 上限和 notice queue 上限。
- [x] 明确控制帧从“完整读入”到“handler 开始”“response 入 urgent queue”“物理发送开始”的时间点。
- [x] 为 heartbeat、auth/open、data request、notice 分别定义 request 生命周期和关闭时行为；data request 在 connection context 取消后不再生成 response，RPC pending 和 writer 等待者确定性退出。
- [x] 增加可测试的阶段性观测点，至少能区分：
  - frame 尚未被 reader 读到；
  - frame 已读到但未分流；
  - frame 已进入业务队列；
  - handler 尚未开始；
  - handler 已生成 response 但尚未 enqueue；
  - response 已 enqueue 但等待前一个 frame；
  - response 已开始物理发送；
  - response 已完成物理发送。
- [x] 在测试中使用事件 channel、可控 I/O 和确定性 barrier，避免只使用随机 sleep 证明并发行为。

### 3.2 拆分 socket reader、业务处理和 physical writer

#### Reader / framer

- [x] reader 只负责从 socket 读取完整 frame、校验 frame 长度并把完整 payload 交给 classifier。
- [x] reader 不执行磁盘 I/O、上游 RPC、notice 回调或 response physical write。
- [x] reader 不因为 data handler 尚未完成而停止读取控制帧。
- [x] reader 关闭时必须唤醒所有下游队列和等待中的 request。
- [x] 保留 TCP 字节流的顺序和完整 frame 边界，不允许按业务字段拆分或拼接 frame。

#### Classifier / dispatcher

- [ ] 在唯一入口解析业务 header，完成 flag、opcode、request_id、session_id 和 body 长度的边界校验。
- [ ] 控制帧和数据帧在此处分流，不能让每个业务 handler 自己重复判断优先级。
- [x] 对非法或未知 frame 走统一协议错误和 connection close 路径。
- [x] dispatcher 只做分类和入队，不同步调用外部业务回调。

#### Physical writer

- [x] 每条连接保留唯一 physical writer，禁止多个 goroutine/thread 直接写同一个 socket。
- [x] 当前 frame 继续不可中断；一旦开始写，必须完整完成或按统一 I/O 错误关闭连接。
- [x] 下一帧选择时 urgent 优先于 normal。
- [x] writer enqueue 的业务 API 不等待 frame 物理写完成；写失败通过统一连接错误状态传播。
- [x] writer 必须有明确的当前 frame、队列关闭、队列清空和 pending request 唤醒语义。
- [x] 需要限制 urgent 长时间占满 normal 时，使用固定 8 帧普通 urgent burst；normal 非空时获得发送机会，heartbeat 不受该公平配额延迟。
- [x] 对物理写入设置可验证的超时或连接失败边界，避免 writer 因对端永久不读而无限挂起；生产连接沿用对应 heartbeat timeout，默认 transport 构造仍可显式使用无超时模式。

#### Rust 侧专项

- [x] 重新组织 `TransportClient::spawn_io_loop`，避免“清空出站队列后才读 socket”的隐式批量行为。
- [x] reader 和 writer 至少要在调度上互不依赖；若仍共用一个线程，必须有显式单步、公平和最大发送批次边界，并证明不会持续跳过 read。
- [x] `recv_payload` 的接收所有权保持单一；同一 receiver 由 mutex 串行保护，并有并发消费者回归测试。
- [x] `GatewayConnection::dispatch_response` 不得执行不可控的同步 callback；callback 应改为入事件队列或独立 worker。

#### Go 侧专项

- [x] 拆开 `transport.Runtime.Run` 的 ReadFrame、HandlePayload、WriteResponsePayload 串行链。
- [ ] 统一 `Runtime`、gateway-storer RPC connection 和 client connection 的 reader/writer 生命周期。
- [x] `PriorityWriter` 只承担 physical write 和优先级选择，不让业务调用方等待物理写完成。
- [x] 所有 response 和 notice 的写入错误都进入所属 connection 的统一收束路径。

### 3.3 建立控制处理模型

#### Heartbeat fast lane

- [x] `ConnHeartbeat` 和 `LinkHeartbeat` 进入独立快速处理路径。
- [x] heartbeat 处理不得等待 data queue、data worker、storage backend、upstream round trip 或 notice writer。
- [x] heartbeat response 生成后立即进入 urgent writer queue。
- [x] watchdog 的 mark 时机固定为“合法 heartbeat 已被业务边界接受”，不能因为 response physical write 或其他业务回调延后。
- [x] heartbeat request/response 的 urgent 分类继续由 transport/connection 的唯一控制闸口完成。

#### Lifecycle lane

- [x] 为每条 connection 建立唯一生命周期状态机，统一持有 auth/open/close 的真实状态。
- [x] `AuthStart` 与 `AuthFinish` 只能按同一条生命周期序列推进。
- [x] 同一 connection 同时最多一个 auth 过程在飞。
- [x] 同一 connection 同时最多一个 `SessionOpen` 过程在飞。
- [x] auth 与 open 互斥；已打开 session 的数据请求不进入该互斥区。
- [x] auth/open 的状态更新、失败回滚、超时和 connection close 必须由同一个状态所有者收束。
- [x] 不允许在多个 worker 中各自维护一份 `auth_in_flight`、`open_in_flight` 或 session lifecycle 镜像。

#### Session control and close barrier

- [x] `SessionDescribe` 使用稳定 session 状态读取，不阻塞 heartbeat lane。
- [x] `SessionCloseNotice` 进入终止型控制路径，定义目标 session 的 data admission、在途任务和后续 response 的边界。
- [x] close 到达后，后续属于该 session 的 data request 必须明确返回 session unavailable、被取消或被丢弃，不能靠竞态决定；close 前已在途且晚返回的 response 丢弃。
- [x] close notice 的发送继续走 urgent control，但不把它改成等待 response 的同步 RPC。
- [x] close 与 data changed notice 之间建立唯一顺序决策点，不能让两个 notice worker 各自决定发送顺序。

### 3.4 建立两级数据流水线

#### Data admission

- [x] reader 完整接收并校验数据 frame 后，进入有界 data admission queue。
- [x] data admission 不等待磁盘完成，也不等待 response 物理发送完成。
- [x] 每条 connection 初始使用两个 data execution worker，并保留固定 8 个 payload admission 槽位。
- [x] 超出窗口时使用明确的有界反压；不得无限扩容 payload 内存。
- [x] data queue 满时不能锁住 control queue、control worker 或 urgent writer。
- [x] TCP 中控制帧位于大量数据帧之后时，按有界 ingress 规则处理；loopback 测试验证 data admission 全满时 heartbeat 仍可被 reader 读取，但不承诺字节流层面的越过前置数据帧。

#### Data execution

- [x] data worker 从 admission queue 取走请求后立即释放 queue lock，再执行解析后的业务动作。
- [x] 数据 worker 不持有共享队列锁、session registry 锁或 connection state 锁执行磁盘 I/O、上游 RPC 和外部回调。
- [x] `ReadAt` response 进入 normal writer queue 后，数据 worker 可以继续处理下一项。
- [x] `WriteAt` response 只在写入提交成功后生成；data changed 通知不作为 response 生成的同步前置条件。
- [x] response 可以乱序返回，但必须使用原 request_id；未知或已经取消的 request response 按统一规则丢弃。Go storer RPC 在 context cancel 后删除 pending，迟到 response 不再投递。
- [x] 对同一个 session 建立有序数据调度规则：
  - 连续 read 可以并行；
  - write 需要按照请求提交顺序执行；
  - read 不能越过前序 write；
  - close 是该 session 的排他 barrier；
  - 不同 session 之间不互相占用对方的 session 顺序锁。
- [x] 如果底层 storage 当前不支持上述并发语义，先在 session data scheduler 收窄并发边界，不把不确定性扩散到 transport；普通 `os.File` 的 syscall 仍不可强制中断，采用取消前后检查和 response 丢弃语义。

#### Data response

- [x] data response 只提交给唯一 physical writer，不在 data worker 中直接写 socket。
- [x] normal response 不能阻止 reader 读取后续 frame。
- [x] normal response 的发送慢只能消耗 normal output budget，不得阻止 heartbeat response 进入 urgent queue。
- [x] writer 发生错误时，所有对应 request 都能被确定性唤醒，不能遗留永久等待。

### 3.5 拆除同步 notice 和同步 fanout

- [x] 将 `SessionService.Write` 的 `writeCommittedHook` 从同步外部通知改为内部事件入队。
- [x] notice worker 在锁外执行跨连接发送。
- [x] 对同一目标 session 的 `SessionDataChangedNotice` 支持合并重复事件，避免一次写入 fanout 造成大量重复 payload。
- [x] `SessionCloseNotice` 不允许被 data changed 合并或覆盖；Gateway、whole 和 storer-gateway link 统一通过 `transport.NoticeGate` 做 close/data-changed 的单点决策。
- [x] gateway `serveFrames` 读到 storer notice 后只做校验、映射和入 notice queue，不同步调用 client runtime writer。
- [x] whole 模式的本地 notice bridge 同样不能在数据 handler 内等待 client physical writer。
- [x] notice queue 满时定义丢弃、合并、关闭 connection 或记录错误的唯一策略；不能在不同调用点各自阻塞等待。
- [x] 跨连接 notice worker 退出时，必须释放或失败所有未发送 notice，不得悬挂调用方。

### 3.6 关闭、取消和错误收束

- [x] connection close 先切换唯一 connection state，阻止新的 request 入队。
- [x] reader 收到 EOF、协议错误或 transport error 后，通知 control/data/notice 三条路径停止接收。
- [x] writer close 唤醒所有 enqueue、pending response 和队列容量等待者。
- [x] data worker 对已取消 request 不再发送 response；已经开始的磁盘动作按底层可支持的取消语义处理。`SessionService` 和 remote proxy 会传播 context，普通 `os.File` 只能在 I/O 前后检查取消。
- [x] lifecycle worker 在 close 时回滚并冻结 auth/open in-flight 状态，不留下半开状态；accepted connection shutdown 和晚返回 transition 有测试。
- [x] session close 只影响目标 session；connection close 才收束整条 connection 下的所有 session，Gateway scope 回归已覆盖两种边界。
- [x] 任何 worker 都不能把“等待另一个 worker 退出”放在持有共享锁的区域内；Go 锁审计与 Rust disconnect callback 重入测试确认外部 callback/worker 等待均在锁外。
- [x] 关闭流程本身需要有确定性测试，不能只依赖 defer、进程退出或 socket 对端自然断开。

### 3.7 补充确定性测试

所有以下测试都应使用可控连接、事件 barrier 和明确 timeout，不以随机 sleep 作为唯一证明。

#### 控制与数据并行

- [x] gateway client：阻塞 `ReadAt` handler，同时注入 `ConnHeartbeat`，验证 heartbeat handler 独立进入。
- [x] storer link：阻塞 `WriteAt` 提交回调，同时注入 `LinkHeartbeat`，验证 heartbeat handler 独立进入。
- [x] gateway-storer：阻塞 storer notice 到 client 的转发写入，同时让 storer heartbeat response 到达，验证 `serveFrames` 仍能读取 response。
- [x] storer RW/RO：阻塞 RO `SessionDataChangedNotice` notifier，验证 RW `WriteAt` 不等待该回调；link heartbeat 独立 lane 回归同时覆盖 heartbeat 不被业务回调占用。
- [x] whole：当前 data frame 物理写阻塞、data changed notice 进入 normal 队列时，验证 client connection 仍可处理 heartbeat。

#### Writer 和队列

- [x] 当前 normal frame 被人为阻塞时，urgent frame 只能在当前 frame 完整结束后发送，不能发生 frame 交叉。
- [x] 当前 normal frame 结束后，urgent response 不被已排队的 normal frame 越过。
- [x] writer physical write 阻塞时，业务 handler 不因等待 `done` 而停止 reader。
- [x] urgent queue 满时，验证 heartbeat 的等待、失败和 connection close 行为确定，不允许永久挂起。
- [x] normal queue 满时，验证 heartbeat 仍可进入 control lane 和 urgent queue。

#### 数据流水线

- [x] 第一个 `ReadAt` 阻塞在读盘时，第二个 `ReadAt` 可以完成接收并进入有限在途窗口。
- [x] 第一个 `ReadAt` response 的 physical write 被阻塞时，第二个 `ReadAt` 可以开始读盘。
- [x] 两个 `WriteAt` 按同一 session 的请求顺序提交，不能后写先提交。
- [x] 连续 read 可以并行，但 read/write barrier 不被打破。
- [x] data queue 满后产生反压，但 control queue、heartbeat 和 close 仍有独立进展机会。

#### 协议状态和收束

- [x] 并发 `AuthStart + AuthStart` 只有一个进入有效流程。
- [x] 并发 `SessionOpen + SessionOpen` 只有一个进入有效流程。
- [x] `AuthStart + SessionOpen` 不能同时改变 lifecycle 状态。
- [x] 已打开 session 的 `ReadAt/WriteAt` 可以与 auth/open 过程并发；transport 已有 lifecycle handler 阻塞时 data lane 仍进入的回归，业务 session mapping 继续由上层 ownership 校验。
- [x] `SessionCloseNotice` 到达后，后续 data admission 和旧 data response 行为符合统一 close barrier，已有 close barrier 和 response discard 测试。
- [x] connection close 时控制、数据和 notice 等待者按 connection context、writer Done 和 pending waiter 收束，已有 runtime/RPC/notice worker 退出测试。

#### 受控带宽验收

- [x] 使用约 `3Mbps` 的受控网络条件。
- [x] 使用接近单帧上限的 `ReadAt/WriteAt` payload。
- [x] 持续产生 data 负载，同时在负载中周期性发送 heartbeat。
- [x] 记录 heartbeat 从读入、处理、入 urgent queue 到 response 完成的分段延迟。
- [x] 区分“单个当前 frame 正在发送”与“业务/队列/回调长期阻塞”两类情况。
- [x] 验证 watchdog 窗口内不因数据处理串行化而误判 connection 或 route 失效；accepted client connection 受控带宽测试已覆盖真实 bootstrap、writer 和 watchdog。

### 3.8 复用收敛与 whole 装配约束

- [x] 保持 `server/internal/proto` 作为 server wire/body/压缩语义的唯一实现；新增异步 dispatcher 不得重新实现 header、body 或 status 编码。
- [x] 保持 `server/internal/transport`、`PriorityWriter` 和 urgent control gate 的唯一底层实现；client connection、storer link 和 gateway-storer RPC 只通过参数和边界 handler 装配差异。
- [x] 保持 Gateway 与 whole 共用 `gatewayclient.NewHandler`、`ServeAcceptedClientConnection` 和 client connection state 语义；whole 只注入 `LocalAdapter`、本地 TLS 和本地 notice notifier 等特殊参数。
- [x] 将 `LocalAdapter` 与 `storer/gateway/link/data_plane_handler` 的重复 data-plane dispatch、session error mapping 和 response 语义收敛到共享核心；共享核心不能反向依赖具体网络连接。
- [x] 对 `gateway/storer/data_plane.go` 保留其 remote proxy 边界：route lookup、request/session 映射、上游 response 校验属于 Gateway 语义，不下沉到本地 backend，也不复制到 whole。
- [x] 对 gateway-storer register/notice/pending-response 的特殊生命周期复用通用 reader/classifier、writer 和 close primitive，不复制 client-facing auth/session handler。
- [x] 增加 whole 与独立 Gateway 的协议 parity 测试：同一组 auth/open/describe/read/write/close/heartbeat 输入，在两种装配下产生相同的 client-facing header、body、status 和 urgent 分类。
- [x] 共享 data-plane 核心已在不增加反向依赖的情况下成立；LocalAdapter 与 storer link handler 只保留各自边界，不再复制业务分派。

### 3.9 同步文档和收束

- [x] 实现完成后同步更新 `docs/development/runtime-structure.md` 的运行时结构基线。
- [x] 本轮未改变正式协议 wire format、frame 边界、request/response 配对或 urgent 语义；不需要更新 `docs/protocols/network/`，实现边界已记录在 runtime 文档和本 TODO。
- [x] 更新 `docs/projects/server/network.md` 的连接层发送、notice bridge 和 data changed 口径。
- [x] 每个子步骤完成后写入对应日期的 `docs/progress/YYYY-MM-DD.md`。
- [ ] 当前 todo 只保留尚未完成的工作；完成项归档后从本文档删除或重写为下一轮待办。

## 4. 开发原则约束

本节严格对应仓库级 [开发原则](../development/development-principles.md)，并补充 [运行时结构约定](../development/runtime-structure.md) 对异步 worker、队列和关闭路径的要求。

### 4.1 极简核心原则

- 第一阶段只实现一个最小闭环：一条连接、一个 heartbeat fast lane、一个 lifecycle lane、一个有界两级 data pipeline、一个 physical writer。
- 不提前设计多优先级、多租户、多级 QoS、可插拔调度器或无限可配置 worker pool。
- 先证明 heartbeat 不再被数据处理饿死，再扩展吞吐和异常策略。
- “两级”必须保持明确含义，不把所有未来可能的缓存、批处理、重试和合并都塞进本次流水线。
- 如果某个跨连接通知当前只需要异步入队，就不要先抽象成通用事件平台。

### 4.2 激进更新原则

- 新结构成立后，直接替换 `ReadFrame -> HandlePayload -> WriteResponse -> ReadFrame` 的旧串行入口。
- 不长期保留同步 runtime 和异步 runtime 两套主路径。
- 不在旧同步 callback 外面再套一个“兼容异步壳”，导致实际仍由旧路径控制生命周期。
- 新接口切换完成后删除旧入口、旧分支、旧等待语义和只服务旧结构的 helper。
- 复现测试在新结构下应改为稳定通过的回归测试，不保留“故意失败测试”作为长期状态。

### 4.3 单一真实来源原则

- connection lifecycle 状态只由一个 lifecycle state owner 持有。
- auth/open 的 in-flight 状态不能同时存在于 handler、worker、session registry 和 transport runtime 多份副本中。
- request 的 pending、取消、完成和 response 丢弃状态必须有唯一 owner。
- data queue 的容量和在途计数必须由 data pipeline owner 统一维护。
- urgent/normal 的最终发送选择只能由 physical writer 决定。
- notice 合并和 close barrier 只能由唯一 notice scheduler 决定。
- watchdog 的 mark 和 timeout 判定必须保持现有唯一真实来源，不在多个 worker 中各自维护一套 deadline。

### 4.4 边界闸口原则

- reader/classifier 是 frame、header、flags、opcode、request_id、session_id 的唯一入口闸口。
- control lane 是 auth/open/close 状态互斥规则的唯一决策点。
- data admission 是数据在途数量、payload 资源和 session ownership 的唯一闸口。
- writer 是 urgent/normal 发送优先级和 frame 完整性的唯一闸口。
- close/cancel 是 request、session、connection 收束语义的唯一闸口。
- 业务 worker 默认只处理已经通过边界校验的数据，不在多个内部层重复实现一套协议判断。

### 4.5 结构重构与层次依赖原则

重构必须真正拆开职责，至少形成以下层次：

1. 底层 transport：完整 frame 读写、physical writer、队列容量、I/O 错误。
2. 中层 connection runtime：reader/classifier、control/data dispatcher、request lifecycle。
3. 控制协作层：heartbeat fast lane、lifecycle state machine、session close barrier。
4. 数据协作层：data admission、bounded worker、session ordering、response handoff。
5. 上层业务层：gateway/storer/client/whole 的路由、session 和 notice 语义。

约束：

- Go 依赖保持单向下沉，优先形成无环包依赖。
- transport 不反向依赖 gateway、session 或 storage 业务。
- data worker 不直接拥有 physical socket 写权限。
- notice worker 不直接修改 lifecycle state；需要改变状态时通过明确接口进入唯一 state owner。
- 不用一个新的“大 Runtime”把 reader、生命周期、数据流水线和 notice fanout 再次混在一起。

### 4.6 删除优先原则

每新增一个 queue、worker、锁或状态字段，都必须先回答能否通过删除旧同步等待解决问题。

优先删除：

- reader 对 handler 的同步等待；
- handler 对 physical writer 的同步等待；
- notice callback 对跨连接写入的同步等待；
- `writeCommittedHook` 对 notice fanout 的同步依赖；
- 旧的“清空出站队列后才读 socket”隐式批量循环；
- 不再由新 lifecycle state owner 使用的旧状态副本。

禁止以“以后可能还要兼容”为理由长期保留两套并行调度模型。

### 4.7 测试覆盖原则

本次改动属于并发模型、状态流转、资源释放和故障恢复的同时变化，测试不能只覆盖正常读写。

必须优先覆盖：

- heartbeat 与 ReadAt/WriteAt 的竞争窗口；
- urgent 与当前 normal frame 的边界行为；
- reader、handler、writer、notice worker 的独立停止；
- auth/open 的协议互斥；
- response 乱序和 request_id 配对；
- close barrier 与在途数据；
- data queue 满、urgent queue 满和 socket 写阻塞；
- storer RW/RO 通知 fanout；
- gateway notice bridge；
- 受控 `3Mbps` 和接近 `64KiB` frame 的实际时序。

每个新增测试都要说明它保护的是哪一个并发契约，避免只通过测试实现细节而没有保护真实行为。

### 4.8 文档跟随实现原则

- 本文档只记录尚未完成的目标、现状、工作和约束，不记录已经归档的完成项。
- 实现结构稳定后，本文档中的临时方案必须收束到正式协议和项目文档，不保留互相矛盾的旧口径。
- 如果实现决定改变队列模型、worker 生命周期、并发上限或 close 语义，必须同步更新 `runtime-structure.md` 和对应网络文档。
- 如果协议语义没有变化，正式协议文档只补充并发和实现边界，不重复描述代码内部类型。
- 每个子步骤完成后先归档，再更新当前 todo，避免进度文档和待办文档各自维护一份状态。

### 4.9 运行时结构硬约束

按照 [运行时结构约定](../development/runtime-structure.md)：

- 每个常驻 worker 必须有明确 stop 条件、唤醒方式和资源释放路径。
- 队列 owner 负责锁和一致性；锁内只做状态更新、快照或所有权转移。
- 不在共享锁内执行磁盘 I/O、socket I/O、外部通知或潜在重入 callback。
- 单步接口保持单步语义；不得让底层接口偷偷 drain 当前队列。
- 批量行为必须有明确的批量边界；本次 reader 不得再使用“清空所有出站后才读取”的隐式批量语义。
- 顺序、优先级、去重、幂等和 close barrier 必须各自有唯一决策点。
- queue 满、worker stop、connection close 和 request cancel 必须能够互相唤醒，不能依赖额外的偶然事件。

### 4.10 复用与装配约束

- 协议、frame transport、urgent 分类、client-facing Gateway handler 和 session/data-plane 业务语义，各自只能有一个最终实现；whole 通过装配现有组件和注入特殊 backend 参数成立。
- 复用优先发生在稳定的底层能力和唯一业务决策点，不把不同生命周期的 gateway client、gateway-storer 和 storer-local handler 粗暴合并成一个大 handler。
- adapter 只能把具体 backend 或远端连接转换为已有接口；如果 adapter 内再次完整执行一套协议分派，必须先判断是否应该把语义核心下沉并让 adapter 只负责边界转换。
- 同一 data-plane 操作的 body 校验、压缩、status 映射和 response 构造不得在 LocalAdapter、远端 storer handler、Gateway proxy 中各自维护最终规则；边界所需的 route/session/request 映射应保留在边界层。
- whole 不得因为没有外部 gateway 连接就复制 client auth/session/heartbeat 逻辑；它只能替换 route/session backend 和 listener/notifier 装配。
- 跨语言实现属于必要的语言边界，不以“单一真实来源”为理由制造不可编译的跨语言共享层；协议一致性由正式协议文档、共享测试向量和 parity 测试保证。
