# TODO：控制处理与数据处理分流、两级异步流水线

> 状态：已归档。主链路与本轮收尾项均已完成；后续并发改动另开 TODO。
>
> 范围：`client <-> gateway`、`gateway <-> storer` 两条网络边，以及 `whole` 模式复用的 client runtime。
>
> 协议基线：不改变现有业务帧格式、frame 边界、request/response 配对规则和 urgent control 的发送优先级语义。

## 1. 目标要求

### 1.1 要解决的问题

链路的问题不是单个 `64KiB` frame 的发送时间，而是数据面长期占用 reader、handler、跨连接回调或 writer 等待，导致控制面没有调度机会。典型阻塞链包括：

- socket reader 等待普通发送队列清空后才重新读取 socket；
- reader 读取一个数据帧后同步等待磁盘、上游 RPC 或业务 handler；
- 数据 handler 等待 response 物理写完成；
- gateway-storer reader 同步等待 notice 转发到另一条连接；
- RW 写提交同步等待 RO `SessionDataChangedNotice` fanout；
- Rust notice callback 在接收循环中直接执行不可控外部回调。

本次结构的目标是让 heartbeat、auth/open 生命周期和 session close 控制不依赖数据帧业务处理完成；数据面使用有界、两级、可取消的异步流水线；所有出站帧仍由单一 physical writer 完整发送。

### 1.2 不可改变的传输条件

1. 一个 frame 的长度头和 payload 必须连续完整发送。
2. 紧急 frame 不能打断正在发送的 frame，只能在当前 frame 完成后参与下一帧选择。
3. TCP 是有序字节流，控制帧不能越过已经排在它前面的数据帧。
4. 不修改业务 header、body、压缩码、`60KiB raw` 上限和 status 语义。
5. request/response 仍通过 `request_id` 配对，response 可以乱序返回。
6. notice 仍是单向消息，不通过新增 response 变成 RPC。

### 1.3 目标运行时结构

```text
TCP socket
    |
    v
reader / framer -- 每轮读取一个完整 frame
    |
    v
classifier -- header、flags、opcode、request/session 标识和 body 边界唯一闸口
    |                         |
    v                         v
control lane             bounded data lane
heartbeat                 admission + 两个 data worker
auth/open                 ReadAt / WriteAt
close barrier             response handoff
    |                         |
    +------------+------------+
                 v
          single physical writer
          heartbeat > urgent > normal
```

### 1.4 控制面要求

- `ConnHeartbeat`、`LinkHeartbeat` 必须进入独立快速 lane。
- heartbeat handler 只做协议校验、watchdog mark 和 response 生成，不等待磁盘、数据队列、跨连接通知或 response 物理写。
- auth/open 使用唯一 lifecycle state owner；同一 connection 同时最多一个 auth、最多一个 `SessionOpen`，auth 与 open 互斥。
- 已打开 session 的 `SessionDescribe`、`ReadAt`、`WriteAt` 不进入 auth/open 互斥区。
- `SessionCloseNotice` 是 lifecycle barrier，close 后的数据 admission 和旧 response 必须有明确的丢弃或 unavailable 语义。
- control response 入 urgent writer queue 后，handler 不等待 physical write 完成。

### 1.5 数据面要求

- reader 只把完整 frame 交给有界 data admission，不执行磁盘、RPC、notice 回调或 socket write。
- 每条连接固定两个 data execution worker，并保留固定 admission 槽位；窗口耗尽时只对数据施加反压。
- 连续 `ReadAt` 可以并行；同一 session 的 write 以及 read/write 交错保持必要顺序。
- 数据 worker 只把 response 交给唯一 writer，不直接取得 socket 写权限。
- response 入队和 response physical write 解耦；慢 normal writer 不阻止 heartbeat 进入独立 urgent 队列。
- connection close 或 context cancel 后，未完成 data request 不再生成 response；已经提交的写入仍执行 committed hook。

### 1.6 完成判定

主链路完成需要同时满足：

- 数据 handler、磁盘 I/O 或 response writer 阻塞时，heartbeat 仍能被 reader 读取、独立处理并入 urgent queue。
- 当前数据 frame 保持完整发送，urgent 只在下一帧选择时插队。
- gateway-storer notice 转发阻塞时，reader 仍能读取 LinkHeartbeat response。
- RW 写入触发的 RO data-changed fanout 不占住 RW 数据处理或 heartbeat lane。
- 两个在途数据请求形成流水线，data handler 不等待前一个 response 物理发送完成。
- data admission、urgent queue、normal queue、writer error、context cancel 和 connection close 都有确定性收束路径。

## 2. 当前现状

### 2.1 统一 classifier 和分流

`server/internal/transport.ClassifyFrame` 是生产业务连接的唯一 frame 闸口。它输出包含原始 payload、解析后的 header 和 body 的 `transport.Frame`，并根据 profile 把 frame 分到 heartbeat、lifecycle 或 data lane：

- `ClientFacingProfile`：client-facing `SessionOpen` 必须携带 `auth_id` body；接受 client auth、open、describe、I/O、heartbeat 和 close notice。
- `StorerLinkProfile`：route-facing `SessionOpen` body 必须为空；接受 open、describe、I/O、LinkHeartbeat 和 close notice。
- `GatewayStorerProfile`：接受 StorerRegister request、上游 response 和 storer close/data-changed notice。
- `GenericProfile`：保留给只拥有自定义协议校验的底层测试 handler，兼容旧的 `HandlePayload` 接口。

classifier 统一处理：

- frame 至少包含完整业务 header；
- protocol version、header length、reserved、flags、request_id 和 notice/response 方向；
- 已知 opcode、session_id 是否应为零或非零；
- request body 的固定或变长边界，包括 auth、SessionOpen、ReadAt、WriteAt、heartbeat、register 和 notice body；
- 非法 request 生成 `BadHeader`、`BadBody` 或 `UnsupportedOp` response；非法 notice、无法建立 response 的 header 和非法 response 进入协议关闭路径。

Runtime、client connection、storer link 和 gateway-storer reader 共用 `ReadFrameInto`、classifier 和 `PriorityWriter`。生产 handler 接收已解析 frame；旧的 `HandlePayload` 只保留为直接业务单元测试和 generic handler 入口。

### 2.2 控制、数据和 writer

- Go `transport.Runtime` 已拆成 reader、heartbeat lane、lifecycle lane、有界 data scheduler、两个 data worker 和单一 writer。
- `PriorityWriter` 每轮只选择一个完整 frame，heartbeat 优先于普通 urgent，普通 urgent 连续八帧后在 normal 非空时让出一次机会。
- writer 的队列准入不等待 physical write 完成；物理写失败关闭连接并唤醒 pending waiter。
- Rust `TransportClient` 每轮最多发送一个完整 frame 后重新获得 socket read 机会；`recv_payload` 接收所有权保持单一。
- Rust `GatewayConnection` notice 已移出 receive loop；断线后未开始的 notice 不再派发，disconnect callback 在锁外执行。

### 2.3 业务和 whole 复用

- whole 直接复用 `gatewayclient.NewHandler`、`ServeAcceptedClientConnection`、client connection state、transport runtime 和现有协议，只注入 `LocalAdapter`、本地 TLS 和本地 notice notifier。
- `LocalAdapter` 与 storer link handler 共同使用 `SessionDataPlane`，共享 open、describe、read、write、close、压缩和 status mapping 语义。
- gateway-storer 保留自己的 register、pending response 和 notice queue 边界，但复用通用 frame reader、classifier、writer 和协议错误收束。
- 不存在 whole 专用 wire codec、client auth/session/heartbeat handler 或薄桥接协议。

### 2.4 已验证的并发窗口

现有测试已覆盖：阻塞 data handler、阻塞磁盘/提交回调、物理写阻塞、满 urgent/normal 队列、data admission 满、close barrier、response 丢弃、notice bridge、RW/RO fanout、whole parity、Rust notice worker 和约 `3Mbps` 大帧 watchdog 负载。

## 3. 工作内容

本节记录本 TODO 曾经覆盖的工作及其完成口径。主链路的 classifier、控制/数据分流、两级 pipeline、writer 优先级和 whole 复用已经完成。

### 3.1 跨连接 close 顺序收束：已完成

gateway-storer、gateway client、whole notice bridge 现已统一 close 顺序和淘汰口径：

- route disconnect、upstream close、client close 和 connection close 同时发生时，只允许一个 close notice 事实穿过每个目标 session。
- close notice 一旦进入目标 connection 的 urgent admission，后续 data-changed notice 不能越过 close；已经入队但尚未发送的 stale data-changed 必须按现有 `NoticeGate` 规则丢弃。
- notice worker 停止时，未执行队列项必须释放或明确丢弃，不能让 reader、Core fanout 或 connection close 永久等待。
- 测试使用确定性 I/O barrier 覆盖 current frame、queued stale notice、client writer 和 route close 的交错顺序，不依赖 sleep 证明。

验收已通过：每个 session 至多收到一次 close；close 前已接受的数据 response 可以按规则丢弃；close 后不再产生 data-changed；所有 worker 在 connection close 后退出。

### 3.2 不可取消外部 callback 的高层隔离：已完成

Rust `GatewayConnection` 现有结构并不伪造普通闭包的强制取消，而是固定高层隔离边界：

- disconnect 必须先切换唯一 connection state，使新 callback 不再入队或开始执行。
- 已在执行的 callback 不能持有 transport/lifecycle 锁，也不能阻止其他连接的 heartbeat 和 close 收束。
- callback 已在独立 notice worker 中执行；其阻塞只占用当前连接的 notice worker，不持有 transport/lifecycle 锁，也不阻止 receive、heartbeat 和 disconnect 收束。
- 对普通不可取消 callback 不增加超时杀线程或额外无限 worker；连接关闭先完成状态冻结，callback 返回后其写入和 lifecycle transition 仍由关闭边界拒绝。

验收已通过：阻塞 callback 时，断线能完成 transport close；排队 notice 在关闭后丢弃；callback 返回后不能写入已关闭连接或重新改变 lifecycle 状态。

### 3.3 普通文件 I/O 的边界记录：已完成

普通 `os.File` 的 `pread/pwrite` 没有可移植的强制中断接口。当前实现采用 I/O 前后检查 context、取消后丢弃 response、已提交写仍触发 committed hook；只有实现 `ReadAtContext/WriteAtContext` 的 backend 才能在 syscall 前真正取消。

该项不通过增加 transport worker 解决；边界已写入 [server 实现文档](../projects/server/network.md)，并由 storage/session 测试保护“response 已取消不等于写入未提交”的语义。

### 3.4 收尾验证和文档归档：已完成

- 为 3.1、3.2 的新窗口补普通测试和 race 测试。
- 已验证 `go test ./...`、关键 Go 包 race、Rust `cargo test`、`cargo fmt --check` 和 `git diff --check`。
- 本 TODO 现作为当前实现基线归档；后续新增并发工作必须另开 TODO，不在本文档继续堆积历史完成项。

## 4. 开发原则约束

本节对应 [开发原则](../development/development-principles.md)，并补充 [运行时结构约定](../development/runtime-structure.md)。

### 4.1 极简核心和激进更新

- 只保留一条生产主路径：reader、classifier、control/data lane、single writer。
- 不为未来场景增加多级 QoS、无限 worker pool、插件化调度器或第二套协议。
- 新结构成立后删除旧的串行等待、旧的同步 callback 和只服务旧路径的 helper，不保留同步/异步双轨。

### 4.2 单一真实来源和边界闸口

- lifecycle state、request pending、data admission、urgent/normal 选择、notice close barrier 各自只有一个 owner。
- classifier 是 header、flags、opcode、request/session 标识和 body 边界的唯一生产入口。
- control lane 是 auth/open/close 互斥的唯一决策点；data scheduler 是在途数量和 session 顺序的唯一决策点；writer 是帧完整性和优先级的唯一决策点。
- 业务 worker 只处理已经通过边界闸口的 frame，不重复实现协议分流。

### 4.3 层次依赖和复用

- transport 只提供 framing、classifier、writer、队列容量和错误收束，不反向依赖 gateway、session 或 storage。
- connection runtime 负责 reader、lane、request lifecycle；业务层负责路由、session、storage 和 notice 语义。
- whole 必须装配现有 Gateway client 内核和现有 data-plane 核心，通过参数提供本地 backend，不复制协议或做薄桥接。
- adapter 只负责 route/session/backend 边界转换；body 校验、压缩、status mapping 和 response 构造不能在多个实现中各自成为最终真源。

### 4.4 运行时、锁和关闭

- 常驻 worker 必须有明确 stop 条件、唤醒方式、close/cancel 路径和资源释放动作。
- 锁内只做状态更新、快照或所有权转移；禁止在共享锁内执行磁盘 I/O、socket I/O、外部通知或潜在重入 callback。
- reader、handler、writer、notice worker 之间通过 context、Done、bounded queue 和明确 close barrier 互相唤醒，不能依赖偶然的后续事件。
- 单步接口保持单步语义；任何批量 drain 都必须由调用层显式表达。

### 4.5 测试和文档跟随实现

- 并发测试优先覆盖状态竞争、队列满、socket 写阻塞、close/cancel、乱序 response、跨连接通知和受控带宽时序。
- 每个测试保护一个真实并发契约，使用 event channel、barrier 和可控 I/O，不用随机 sleep 作为唯一证明。
- 实现结构、worker 生命周期、队列容量、取消边界或 close 语义变化时，必须同步更新正式运行时文档和进度记录。
- 本文档只保留未完成工作；完成后归档，不保留相互矛盾的历史中间态。
