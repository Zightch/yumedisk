# Server Implementation

## 定位

本文档只描述当前 server 侧实现约定：程序职责与运行形态、来源表、注册状态和实现策略。

协议命令、时序、认证、转发、心跳和发送调度统一以 [`docs/protocols/network/`](../../protocols/network/README.md) 为准：

- [client-gateway](../../protocols/network/client-gateway.md)
- [gateway-storer](../../protocols/network/gateway-storer.md)
- [auth-routing](../../protocols/network/auth-routing.md)
- [data-plane](../../protocols/network/data-plane.md)
- [transport](../../protocols/network/transport.md)

## 程序关系

当前程序关系固定为：

```text
程序 gateway
程序 storer(role=storer | whole)
```

这里要区分：

- `gateway` 是独立程序
- `storer` 是独立程序
- `storer` 程序只有两个运行形态：
  - `role=storer`
  - `role=whole`

不再把 `gateway` 和 `storer role` 混写成同一层级的“角色枚举”。

## 当前三种运行形态

### gateway 程序

职责固定为：

- 对 client 提供 client-gateway 入口
- 接收外部 storer 注册
- 持有 route / auth grant / session 三张来源表
- 负责 route 选择、认证、会话建立、共享数据面代理、notice bridge 与故障传播

协议入口与时序见 [client-gateway](../../protocols/network/client-gateway.md) 和 [gateway-storer](../../protocols/network/gateway-storer.md)。

### storer 程序 `role=storer`

职责固定为：

- 打开本地介质
- 主动连接 gateway 并完成注册
- 在 route connection 上承接 storer 侧业务消息
- 在 `rw` 写入 committed 后，向受影响 `ro session` 发 `SessionDataChangedNotice`
- 维护 gateway 主动喂狗的 `LinkHeartbeat` watchdog

当前共享导出约定为：

- `claim_code_rw` 总是对应一个 `rw` 导出
- `claim_code_ro` 非空时再额外对应一个 `ro` 导出
- `role=storer` 会为这两个导出分别维护独立 route connection
- 两条 route connection 背后仍可共用同一个本地 backend

它不负责：

- 对 client 监听
- 对外暴露 client-facing `Hello`
- 内嵌 gateway client-facing 能力

### storer 程序 `role=whole`

职责固定为：

- 打开本地介质
- 内嵌 gateway core
- 对 client 暴露 client-facing 监听口
- 固定把 route 路由到自己的本地导出集合

约束固定为：

- `whole` 对 client 仍走 client-gateway 协议
- `whole` 的 metadata 来源和 `data changed` 决策来源仍在自己的 storer/backend 侧
- `whole` 不对其他 storer 暴露 storer listener
- `whole` 不走外部 `StorerRegister` 网络注册
- `whole` 的本地 route 注册表里只承载自己的本地导出
- 当前本地导出固定为：
  - 一个 `rw` 导出
  - 可选一个 `ro` 导出

## 当前第一版非目标

当前主线不做以下事情：

- client 直连 storer
- 一个 storer 进程承载多个彼此独立的本地 backend
- locator
- 分片
- 多副本
- route 失效后自动恢复既有 `auth_id` / session
- client-facing session 自动续活
- 历史协议兼容桥

## 来源状态

### gateway 来源

gateway 唯一的控制来源固定为：

- `route_registry`
- `auth_grant_registry`
- `session_registry`

它们只承载路由、授权和会话映射，不再承载 metadata snapshot。

### `route_registry`

表示可用 route，至少承接：

- `disk_id`
- `route_connection_id`
- `auth_verifier`
- `route_state`

当前约束：

- 一个 route connection 只绑定一个 `disk_id`
- 同一时刻一个 `disk_id` 只允许一个活跃 route
- 当前一个 storer 进程可围绕同一个本地 backend 暴露一组本地导出：
  - 必有一个 `rw disk_id`
  - 可选一个 `ro disk_id`

### `auth_grant_registry`

表示 `auth_id` 来源，至少承接：

- `auth_id`
- `client_connection_id`
- `disk_id`
- `expire_at`
- `grant_state`

### `session_registry`

表示 client 可见 session 来源，至少承接：

- `gateway_session_id`
- `client_connection_id`
- `route_connection_id`
- `storer_session_id`
- `disk_id`
- `session_state`

### storer 来源

metadata 与 `data changed` 决策来源固定在 storer/backend 侧：

- `SessionDescribe` 的返回内容由 storer 直接生成
- `rw committed` 后哪些 `ro session` 需要收到 `SessionDataChangedNotice`，由 storer 直接决定
- gateway 不保存 metadata snapshot
- gateway 不维护 backend 分组表

## 注册状态

`route_registry.route_state` 只表示 server 本地注册状态，至少区分：

- 已注册、可接收会话
- 已撤销、等待清理
- 已失效、连接正在关闭

状态迁移只由注册、连接结束和清理路径写入。协议层只定义 `StorerRegister` 与链接失效事实，状态枚举和清理顺序属于 server 实现。

## 本地 backend 与首次初始化

- 本地 backend 的介质由 `storage_file_path` 或 `ram_size` 二选一决定，两者互斥且恰好一个：
  - `storage_file_path`：已初始化的非零大小文件；
  - `ram_size`：内存盘，单位 MB，不落盘。
- 首次运行只看目标配置文件是否存在（默认是可执行文件同目录的 `config.toml`，可用 `-c` 指定其他路径）；不存在才生成模板，已存在则按现有配置加载，不再交互式提问。
- `claim_code_ro` 可以删除以关闭只读导出。

## metadata 与 `backend_id` 当前约定

当前项目采用单一来源原则：metadata 由 storer 直接生成，gateway 只做 session 映射与转发；协议语义见 [data-plane](../../protocols/network/data-plane.md)。

当前最小 metadata 集固定为：

- `disk_size_bytes`
- `read_only`
- `backend_id`

其中：

- `backend_id` 由 storer 在程序启动时为本地 backend 临时生成
- 同一个本地 backend 下的 `rw` 和 `ro` 导出必须共用同一个 `backend_id`
- `backend_id` 不要求跨重启保持不变
- `backend_id` 不进入 route registry
- `backend_id` 不进入 auth grant
- `backend_id` 不进入 gateway session registry

因此当前不做：

- `SessionOpen` 顺带返回 metadata
- gateway 本地回答 `SessionDescribe`
- route metadata 与 session metadata 双份维护

## 当前 bootstrap 实现策略

- `HelloRequest` 与成功 `HelloResponse` body 均为空
- listener 同时配置 cert/key 时，在 TCP 后先完成 TLS，再在 TLS 流内处理 Hello；两者都不配置时直接在 TCP 流内处理 Hello
- 最低 TLS 1.2，同时允许 TLS 1.3
- TLS 文件路径只来自选定的配置文件（默认是可执行文件同目录的 `config.toml`，可用 `-c` 指定）；相对路径按该配置文件所在目录解析，启动时加载失败则直接退出
- gateway `[client]` 与 storer `[whole]` 固定不请求客户端证书
- gateway `[storer].tls_ca_file_paths` 为空时使用单向 TLS；非空时只用这些配置 CA 验证 storer 客户端证书并启用 mTLS
- storer `[storer].tls_enabled` 是拨号端唯一 TLS 开关；仅开启时才从系统 CA 池开始、追加 `tls_ca_file_paths` 并加载可选 cert/key

cert/key 单独配置或启动期 PEM 加载失败都会在程序进入监听/拨号循环前失败；顶层日志输出到 stdout，并以非零状态退出。bootstrap wire 规则见 [transport](../../protocols/network/transport.md)。

## 当前认证实现策略

gateway 当前实现策略为：

- `AuthStart` 生成 connection-bound challenge token
- challenge TTL 当前为 `30s`
- `algo_version = 1`
- 认证材料按 `HMAC-SHA512(key = auth_verifier, msg = salt)` 校验
- 认证失败时当前 gateway 采用随机 `2..5s` 延迟失败路径

当前 storer / whole 侧认证材料约定为：

- claim code 至少 `80` 个字节
- 前 `16` 字节对应 `disk_id`
- 整个 claim code 字节串计算 `SHA512` 得到 `auth_verifier`
- storer 注册时上传的是 `auth_verifier`，不是原始 claim code
- gateway 不保存原始 claim code，只保存 route 侧认证材料

当前 challenge token 的内部编码约定为：

- version
- `connection_id`
- `expire_at`
- `disk_id`
- `salt`
- `HMAC-SHA512` 完整性标签

也就是说，token 当前同时绑定 connection、目标盘、随机盐和过期时间。这个结构属于 gateway 实现细节，不在 `docs/protocols/network` 展开；认证时序见 [auth-routing](../../protocols/network/auth-routing.md)。

## `SessionOpen` 当前 server 策略

- gateway 成功时返回 `OK + session_id`，成功响应不额外携带业务负载
- metadata 一律走后续 `SessionDescribe`
- 若某个 storer 策略选择拒绝新的 open，gateway 当前返回实现自定义状态码 `0x1202`
- 当前 `0x1202` 的项目语义是 `open rejected`，reject response body 为空
- open reject 不消费 `auth_id`
- 被 reject 的 `auth_id` 继续保留，直到后续 open 成功、授权过期、connection 关闭或 route 被撤销

协议层不为 open 失败定义统一业务语义；`SessionOpen` 的公共约定见 [client-gateway](../../protocols/network/client-gateway.md)。

## 当前连接层发送优先级约定

通用调度要求以 [`protocols/network` 的连接层发送调度](../../protocols/network/README.md#连接层发送调度) 为准：当前 frame 不打断，控制帧只在下一帧选择时优先于普通业务帧。本节只记录 server 侧实现策略。

当前 server 侧实现为：

- `sessionio.Runtime` 与 `gateway -> storer` RPC writer 统一使用 `sessionio/writer.PriorityWriter`
- writer 维护 heartbeat、urgent、normal 队列；下一帧固定按 `heartbeat -> urgent -> normal` 选择，urgent 队列非空时永远优先于 normal，不设 burst 上限或让出配额
- 当前正在发送的 payload 不打断；选出完整 payload 后交给 `frame.WriteFrame`，`frame` 只写长度和 payload，不做优先级或业务判断
- 哪些控制帧进入 `urgent control` 由协议边定义，见 [client-gateway](../../protocols/network/client-gateway.md) 与 [gateway-storer](../../protocols/network/gateway-storer.md)
- handler 产生的控制 response 统一经 `sessionio.Runtime.WriteResponsePayload(...)` 写回，由会话层判定是否进入 `urgent`

当前 server 侧数据面并发固定为：

- 每个连接固定 8 个 data worker（`dataWorkerCapacity`）
- data admission 队列容量为 64（`dataPipelineCapacity`）
- 同一 session 的读可以并行；写保持单飞，并等待该 session 已准入的读排空
- 心跳 lane 容量 8，lifecycle lane 容量 16

异步 notice 的输出准入不等待物理 frame 完成：普通 data-changed notice 或 urgent close notice 在对应输出预算耗尽时立即结束目标连接。普通数据 response 和主动 RPC 仍可等待队列容量；任何 frame 一旦开始物理发送，都必须整帧发送完成。

这一轮不做：

- heartbeat 合并、覆盖发送或单槽位去重
- 为极差网络保活

## 运行时结构

- `server` 的 writer、heartbeat 和 reconnect 更偏“常驻 worker + 每轮推进一个最小动作”。
- client 连接看门狗与 storer link 看门狗共用 `server/internal/heartbeat.Watchdog`；两处只保留各自的超时常量和错误文案，不再各持一份 ticker/stop 实现。
- `server/internal/frame` 只做帧定界：`ReadFrameInto` 读 4 字节长度和 payload，`WriteFrame` 写长度和 payload；不 import `proto`、`session` 或存储。
- `server/internal/sessionio.Runtime` 是连接级会话运行时。`read_loop.go` 的读循环只做 `frame.ReadFrameInto` -> `frameclass.ClassifyFrame` -> 投递到 heartbeat、lifecycle 或 data lane -> 下一轮读；投递只入队并返回。`runtime.go` 持有连接、writer 和生命周期状态，`lane/` 下的 heartbeat 与 lifecycle 通过窄接口各自消费控制帧。
- `server/internal/sessionio/frameclass.ClassifyFrame` 是业务连接的唯一 frame 分类入口；`ClientFacingProfile`、`StorerLinkProfile` 和 `GatewayStorerProfile` 只声明连接方向差异，统一完成 header、flags、opcode、request/session 标识和 request body 校验，并把已解析的 `Frame` 交给 lane。
- client connection、storer link 和 gateway-storer reader 共用 `frame.ReadFrameInto`、`sessionio/frameclass.ClassifyFrame`、`sessionio/writer.PriorityWriter` 和统一协议错误处理；client/whole 通过现有 Gateway client runtime 装配，gateway-storer 保留 pending response 与 notice queue 的业务职责。
- `server/internal/sessionio/writer.PriorityWriter` 是常驻单步 physical writer；每轮只取一个完整 payload，交给 `frame.WriteFrame` 写入 socket。normal、urgent、heartbeat 三个队列容量分别为 64、16、4；urgent 永远优先于 normal，没有 burst 上限。
- `server/internal/sessionio/capacity.Estimator` 由 runtime 持有，按连接采样带宽；sessionio 不把带宽状态复制到 transport。
- pause 状态分几个职责点：
  - `server/internal/session.Record.Paused` 是逻辑 session 的生命周期状态，由 session manager 的 `SetPaused` 写入；`BeginIO` 只用它拒绝 Pause 之后才到达的 data 请求。
  - 读循环的 `pauseSeen` 标记按帧的读入顺序产生；Pause 之前读到的 data 帧带 `Frame.AdmittedBeforePause`，即使 `Record.Paused` 已经置位也继续执行。Pause 之后读到的帧不带这个标记，`BeginIO` 返回 `ErrSessionPaused`。
  - `sessionio/writer.PriorityWriter.pausedSessions` 是单条连接上的输出闸，只扣住该 session 已排队的 normal 帧，其他 session 继续发送。`Runtime.SetSessionPaused` 只把后者转发给 writer，不参与准入判断。暂停 session 的 normal 队列入满时（`pausedSessionQueueCapacity`，当前 1024）阻塞在 writer 条件变量上，不再返回 `ErrOutputQueueFull`；数据流水线每连接最多准入 64 帧，正常路径到不了该上限。
- gateway 对每个 session 是按序转发者：client 侧读循环在准入预暂停 data 帧时通过 `Runtime.SetDataAdmissionObserver` 把计数交给按连接维护的 enqueue barrier。该 barrier 由 `gateway/client.Handler.BindRuntime` 在每条真实连接绑定 transport writer 时惰性创建（生产连接由 `connection.ServeAcceptedConnection` 构造 `State`，不经过测试用的 `NewConnectionState`）；重复绑定复用同一 barrier，`UnbindRuntime` 删除条目，重复解绑安全。Pause 处理器在把 `SessionPause` 转发到 storer 之前，等待该 session 的已准入 data 请求全部进入 gateway→storer writer（`routeapi` 的 context observer 由 `gateway/storer/rpc_client.go` 在 `WritePayloadContext` 返回后上报，本地 adapter 在本地 round trip 后上报；入队失败也上报）。barrier 只看入队顺序，不等响应，不增加 wire 字段。超过 client 的 5 秒控制预算时返回 session 级 `StatusSessionUnavailable (0x1201)`，不使用 `0x1205`。
- `SessionPause` 在 gateway→storer 跳上走 normal（有序）通道，因此写在该 session 之前所有 data 帧之后；`SessionResume` / `CompactRenegotiate` 继续走 urgent 通道。client 串行发送控制请求，控制帧之间仍按序。
- storer 在安装 renegotiate 选中的版本之前调用 `Runtime.WaitSessionDataIdle`，等待该 session 的 `dataPending`（request 被读入到 response 入队）归零；读写共用计数，不做 read-time version capture。等待是 close-aware 的：读取时若 `closeBarriers` 已有该 session 的条目（close 已开始），立即返回 false；若等待期间读循环登记了 close barrier，`beginSessionClose` 会唤醒 waiter，waiter 复查 close 状态后返回 false。调用方（`data_plane_handler.handleCompactRenegotiate`）在 false 时不安装版本，直接返回 session 级失败，lifecycle lane 因而能继续处理排队的 close notice。这个设计避免了“renegotiate 等 `dataPending` 归零、close notice 在同一条 lifecycle lane 排队、尚未启动的 data task 又等 close barrier”的循环等待。storer 侧不设任意超时；`dataPending` 归零、close 已开始、runtime 停止是仅有的出口。
- Pause 不等待调度器空闲，也没有 storer 侧排空预算或 `0x1205` 排空超时。Pause 成功响应到达后，预暂停请求的响应可以早于 pauseack，也可以扣到 resume 之后。
- server 的 data admission 是有界队列语义：`read_loop.go` 先占用准入槽，再把 data 帧交给 `data_scheduler.go`；scheduler 启动固定数量的 data worker。读之间可以并行；同一 session 的写保持单飞，并且要等该 session 已准入的读排空。队列满时读循环阻塞在准入槽上，不隐式 drain，也不允许无限扩容 payload 内存。容量与 worker 数见 [当前连接层发送优先级约定](#当前连接层发送优先级约定)。
- data scheduler 的停止条件固定为：每轮先调用 `dispatchDataTask` 直到没有可运行任务；没有任务时阻塞在 `done`、新 data 帧和 completion 三个来源上。`r.done` 关闭后 scheduler 返回；data worker 在 `r.done` 关闭或 handler 返回 `context.Canceled` / `context.DeadlineExceeded` 时退出。
- close barrier 由 `close_barrier.go` 持有：读循环收到 `SessionCloseNotice` 后先登记该 session 的 barrier，并唤醒该 session 的 `WaitSessionDataIdle` waiter（waiter 会复查 close 状态并返回 false，而不是把唤醒当成 idle）；data worker 在调用 handler 前等待 barrier；lifecycle lane 处理完 close 帧后关闭 barrier。close 前已准入的响应在 `sessionClosed` 之后不再写回连接。

### 暂停/恢复测试范围

自动化覆盖：

- `server/internal/session/manager_test.go`：`BeginIO` 在 Paused 时拒绝未标记“暂停前准入”的请求，放行已准入的请求；resume 后恢复正常。
- `server/internal/gateway/client/pause_drain_test.go`：pause 在预暂停写到达 gateway→storer writer 之前保持等待；写入队后才转发 pause；写的响应仍被扣到 resume 之后；enqueue barrier 的 context 超时路径。
- `server/internal/gateway/client/pause_production_test.go`：通过 `connection.ServeAcceptedConnection` + 生产 hook 进入，验证真实连接在 `BindRuntime` 后拥有 enqueue barrier，Pause 等到预暂停写入队后才转发；以及重复 Bind/Unbind 的幂等性。
- `server/internal/storer/gateway/link/pause_drain_test.go`：storer 侧 pause ack 不等已准入的写完成。
- `server/internal/storer/gateway/link/data_plane_handler_test.go`：renegotiate 在 `dataPending` 归零前不安装版本、不返回响应。
- `server/internal/storer/gateway/link/close_renegotiate_test.go`：stalled write + pause + renegotiate + close 不死锁；close 开始后 renegotiate 返回失败且不安装版本；close 后 lifecycle lane 仍可服务心跳。
- `server/internal/sessionio/close_barrier_test.go`：`WaitSessionDataIdle` 跟踪 dataPending，并在 runtime 停止时返回；data admission observer 按 Pause 读入顺序标记。
- `server/internal/sessionio/writer/writer_test.go`：urgent 队列非空时永远先于 normal；暂停 session 队列满时阻塞而不是返回 `ErrOutputQueueFull`。
- `server/internal/gateway/storer/data_plane_test.go`：`SessionPause` 走 normal 通道，并写在此前 normal data 帧之后。

回归固定为：

- `cd server && go test ./...` 全绿。
- 手工执行 pause 后流水线读超过 64 帧：client 先发 `SessionPause`，在暂停期间连续发读请求超过 64 帧，再在同一连接发 `SessionResume`。判定：暂停 session 的帧只计入自己的上限（`pausedSessionQueueCapacity`，当前 1024），不占共享 normal 的 64 配额；在 1024 上限之前数据 worker 继续完成、读循环不阻塞在准入槽；`SessionResume` 仍能被读入并广播唤醒 writer；连接不被 watchdog 断开。若 client 违约持续发送到暂停输出上限，writer 阻塞是预期行为，不再返回 `ErrOutputQueueFull` 或断开连接。
- close 路径与 `failPending` 后 `pausedSessions` 清空，暂停态没有跨连接残留。

## storage I/O 取消范围

server 的数据流水线通过 `context.Context` 取消未完成请求，但取消能力取决于 storage backend 是否提供可中断的 I/O 能力：

- `server/internal/storage/file.Backend` 在进入 I/O 前检查 context，并在读写锁等待阶段响应取消。
- backend 若实现 `ReadAtContext` 或 `WriteAtContext`，则对应操作可以在底层能力允许时响应 context。
- 普通 `os.File` 只实现 `ReadAt` / `WriteAt`。一旦进入这两个系统调用，Go 没有可移植的强制中断接口；连接关闭或 context 取消不能保证它们立即返回。
- 普通文件 I/O 返回后，上层仍会检查 context 并丢弃已取消请求的 response。对 write 来说，如果写入已经提交完成，`writeCommittedHook` 仍然执行，不能把“response 被取消”解释成“磁盘写入未发生”。
- 不通过额外 goroutine 包裹普通 `os.File` 来伪造取消能力。这样只能把阻塞 syscall 泄漏到后台，并且无法可靠判断写入是否已经提交。

因此，连接运行时的取消语义固定为：停止排队、停止生成可回传的 response，并结束连接状态；storage 的提交语义由 backend 返回的实际 I/O 结果决定。

## route / connection / session 清理

当前 gateway 在 route 失效后按以下顺序清理本地状态：

1. 撤销该 route
2. 撤销该 route 名下未消费 `auth_id`
3. 结束该 route 名下活跃 session
4. 对仍在线的 client 发送 `SessionCloseNotice`
5. 清理本地映射

当前 gateway 在 client 连接失效后按以下顺序清理本地状态：

1. 断开该 client 连接
2. 结束该 connection 名下活跃 session
3. 对这些 session 所属 route/storer 发 `SessionCloseNotice`
4. 清理本地映射

当前 storer 在 connection 结束后：

- 关闭该 connection 名下本地 session
- 结束本地 route runtime
- `role=storer` 由对应 route worker 进入下一轮重连

清理产生的协议事实和 notice 语义见 [client-gateway](../../protocols/network/client-gateway.md) 与 [gateway-storer](../../protocols/network/gateway-storer.md)。

## `whole` 的 client-facing 结果

`whole` 虽然内嵌 gateway，但对 client 暴露的仍是标准 client-gateway 协议，协议行为见 [client-gateway](../../protocols/network/client-gateway.md)。

因此：

- client 不需要知道对端是独立 gateway 还是 `whole`
- `whole` 对 client 的心跳超时与连接失效，只关闭该条连接和其名下 session，不结束整个进程
- `whole` 内部本地导出或 shared backend 失效时，映射成标准 session / connection 失效结果
- `whole` 内部 metadata 来源与 `data changed` 决策路径，与独立 storer 模式保持同一语义
