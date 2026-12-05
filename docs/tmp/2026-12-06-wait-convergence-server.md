# Server 等待收束覆盖面（2026-12-06）

范围：`server/internal/**`（auth、bootstrap、frame、gateway、heartbeat、proto、route、session、sessionio、sessionstatus、storage、storer）。

本文件只统计**本进程内互相并发调用的阻塞等待**；网络对端、磁盘等外部依赖只在会长期占住本地协程时记录（C 类），不展开对端实现。代码基线为 `master` 的 `f572e8cc` 加当前工作区未提交修复（`server/internal/gateway/client/handler.go`、`server/internal/sessionio/close_barrier.go`、`server/internal/sessionio/runtime.go` 及两个未跟踪测试）。本次只读统计，未改代码、未跑构建。

## 0. 收束定义与分类

上游产出干净行为：上游在有限步内**必然**把下游等待的条件推进为真，不依赖下游先归还下游正在等的东西（不存在等待环），也不依赖外部再做一个动作。

收束之后，下游只允许两类等待：

1. debug 构建有 fail-fast 预算/可诊断阶段，并且能非阻塞看到卡在哪；
2. release 无界，但由上游干净性保证必然返回。

分类：

- **A** 上游已干净，等待可以保留无界，只需补诊断覆盖；
- **B** 上游不干净（有缺陷），必须先修上游；
- **C** 外部/网络依赖，需要显式超时（链路慢、对端不响应、客户端不读），只记录不深挖；
- **D** no-return 契约：收不干净就不返回，必须把契约写下来。

服务端另有一个既定口径：**数据面不做超时等待**（慢链路大读无法测量；活性靠心跳，回收靠会话关闭）。因此普通 read/write 的响应等待、storage I/O 等待按 D 处理，而不是按普通 RPC 的 C 处理；只有物理写、连接读、bootstrap、控制帧这类有明确活性边界的等待才归 C。

## 1. 结论摘要

| 分类 | 数量 | 条目 |
| --- | --- | --- |
| A | 25 | SRV-01、02、04、05、07、08、09、14、15、16、17、20、22、23、24、25、26、29、30、31、32、33、35、36、37 |
| B | 5 | SRV-10、11、12、19、28 |
| C | 4 | SRV-03、06、13、27 |
| D | 3 | SRV-18、21、34 |

- **当前仍存在的内部等待环：1 条（R1）**，有 5 秒控制预算作为出口：gateway 的 pause enqueue barrier 与 session close barrier 互等（`SRV-12` ↔ `SRV-16`）。
- **历史环已闭合：2 条。**
  - HR1：urgent 被暂停 normal 帧饿死，`f572e8cc` 删除 burst 让步后闭合（`SRV-01`/`SRV-02` 历史）。
  - HR2：storer renegotiate 等 `dataPending` 归零、close notice 排在同一条 lifecycle lane、未启动 data task 等 close barrier，`f572e8cc` 引入等待后形成，当前工作区用 close-aware 唤醒闭合（`SRV-18`/`SRV-16`）。
- **跨进程停顿链：1 条（P1）**，不是严格意义的环：lifecycle lane 的远程调用无 deadline（`SRV-10`/`SRV-11`）可以把读循环拖停，最后只靠客户端心跳 watchdog 或链路心跳 watchdog 收口。
- **B 类最关键的 5 条**：`SRV-10`（SessionOpen 无界远程等待）、`SRV-11`（SessionDescribe 无界远程等待）、`SRV-12`（pause barrier 不感知 close）、`SRV-19`（renegotiate 先等 data idle 再判 Paused）、`SRV-28`（storer 明文 Hello 无本地超时）。
- **C 类（必须显式超时）清单**：物理写 deadline（`SRV-03`）、连接读活性（`SRV-06`）、client→gateway 控制帧 5 秒（`SRV-13`）、storer→gateway 拨号/TLS/Hello/register（`SRV-27`）。
- **D 类契约**：`WaitSessionDataIdle` 不设超时（`SRV-18`，用户已定）；gateway→storer 数据面响应等待（`SRV-21`）；storage I/O 与 storage 锁轮询（`SRV-34`）。

整体判断：服务端的等待结构已经从“出现症状那一层补超时”收敛到“按职责点决定谁推进”。真正还剩的结构性缺陷集中在 **lifecycle lane**：它同时承担 open/describe/pause/resume/renegotiate/close，任一 handler 无界阻塞都会把读循环和 close barrier 一起拖住。数据面本身（scheduler、writer、close barrier）在正常情况下是单向推进的；最需要补的是诊断而不是超时。

## 2. 等待环清单

### R1（当前）：pause enqueue barrier ↔ close barrier（5 秒出口）

```text
client 连接（gateway）
  lifecycle lane: handleSessionControl(Pause)
    -> enqueueBarrier.Wait(ctx 5s)                         [SRV-12]
       -> 等 admitted-before-pause data 请求的 ticket
          -> ticket 只在 handler 真正执行时创建（handleFrameContext）
             -> 未启动的 data task 在 worker 里等 close barrier   [SRV-16]
                -> close barrier 只在 lifecycle lane 处理完 close notice 后关闭
                   -> close notice 排在暂停 handler 之后（同一条 lifecycle lane）
                      -> pause handler 超时 5 秒返回，lane 才继续处理 close
```

链条位置：

- `server/internal/gateway/client/handler.go`：`handleSessionControl` 的 `barrier.Wait(ctx, sessionID)`；
- `server/internal/gateway/client/enqueue_barrier.go`：`Admit` / `Wait` / `ticket`；
- `server/internal/sessionio/read_loop.go`：close notice 先 `beginSessionClose`，再投递 lifecycle lane；
- `server/internal/sessionio/data_scheduler.go`：worker 在 handler 前等 `sessionCloseBarrier`；
- `server/internal/sessionio/lane/lifecycle.go`：处理完 close notice 才 `FinishSessionClose`。

当前出口只有 pause 的 5 秒 `controlRequestBudget`：超时后返回 session 级 `0x1201` 并复位 writer gate，lane 继续处理 close notice，close barrier 关闭，worker 前进。它不是永久死锁，但属于“上游不干净”：pause barrier 没有像 `WaitSessionDataIdle` 那样在 close 开始时被释放。修法见行动计划 B-3。

### R2（历史，已闭合）：renegotiate ↔ close notice ↔ 未启动 data task

```text
storer lifecycle lane: handleCompactRenegotiate
  -> WaitSessionDataIdle 等 dataPending == 0                  [SRV-18]
     -> 未启动的 data task 等 close barrier                   [SRV-16]
        -> close barrier 等 lifecycle lane 处理 close notice
           -> close notice 排在 renegotiate 之后
```

`f572e8cc` 引入 `WaitSessionDataIdle` 时只由 `completeSessionDataTask` 唤醒；close notice 读入后 `beginSessionClose` 不唤醒 waiter，形成环。当前工作区修复：

- `beginSessionClose` 调用 `releaseDataIdleLocked`；
- waiter 被唤醒后复查 `sessionCloseStarted`，close 已开始则返回 false；
- `handleCompactRenegotiate` 在 false 时不安装版本，按 session 级失败返回。

测试：`server/internal/storer/gateway/link/close_renegotiate_test.go`（未跟踪）与 `server/internal/sessionio/close_barrier_test.go`。

### HR1（历史，已闭合）：urgent 被暂停 normal 帧饿死

```text
writer.run: nextRequest
  -> urgent 非空，但 urgentSinceNormal >= urgentBurstLimit(8)
  -> 所有 normal 都属于 paused session，unpausedNormalIndex < 0
  -> w.ready.Wait()，没有任何人会再 Broadcast
```

`f572e8cc` 删除 `urgentBurstLimit` / `urgentSinceNormal`，urgent 非空即优先，环消失。审计记录见 `docs/tmp/第五轮审计工作.md` 的“urgent 被暂停 normal 帧饿死（P1）”。

### HR2（曾被认为的环，实际不成立）：暂停队列满时阻塞 data worker

`d27ffcd6` 的代码注释认为“暂停 session 队列满时等待会 park 所有 data worker，而 resume 还需要 worker 才能被读”，因此选择 `ErrOutputQueueFull` fail-fast。`f572e8cc` 改成阻塞，理由是 `SessionResume` 走 lifecycle lane，不需要 data worker。当前容量关系支持这个判断：每连接最多 64 个已准入 data task，paused session 队列上限 1024，正常路径到不了上限。因此它不是环，但把“容量不变量”变成了必须写进契约的前提（SRV-01）。

### P1（不是环，但会被误认为环）：lifecycle lane 远程等待拖停读循环

```text
gateway lifecycle lane: HandleSessionOpen / HandleDescribe
  -> gateway->storer connection.roundTrip...(context.Background())
     -> 等 respCh / 永不触发                 [SRV-10 / SRV-11]
read loop -> lifecycle channel(cap 16) 满 -> 阻塞 [SRV-09]
dataSlots(cap 64) 满 -> 阻塞                [SRV-07]
data worker 等 close barrier               [SRV-16]
```

它没有形成“storer 也在等 gateway”的回边：storer 的 lifecycle 与 heartbeat 是分离的，数据响应由独立 writer 发出。因此根因是**外部对端不响应 + 本地无 deadline**，归类 B（远程调用缺 deadline 属于上游缺陷），收口依赖客户端心跳 watchdog（10 秒）或链路心跳 watchdog（storer 10 秒）。真正的修法是给 lifecycle 上的远程调用一个与控制帧同级的预算，见 B-1/B-2。

## 3. 逐条明细

### [SRV-01] writer 输出队列满时的条件变量等待
- 位置：`sessionio/writer`，`PriorityWriter.enqueueRequest`（`w.ready.Wait()`）
- 等待形态：`sync.Mutex` + `sync.Cond`；normal/urgent/heartbeat 三个队列，容量 64/16/4；paused session 的 normal 单独计 1024
- 下游：data worker（响应入队）、read loop（错误响应入队）、lifecycle/heartbeat lane（控制响应入队）、storer RPC 调用方（请求入队）
- 上游：`PriorityWriter.run` 的 `nextRequest` 出队；`SetSessionPaused(false)`、`DropQueuedNormalPayload`、`failPending`/`Close` 都会 `Broadcast`；`context.AfterFunc` 在 ctx 取消时 `Broadcast`
- 上游是否干净：**条件性，正常路径是**。未暂停 normal 由 writer 常驻 goroutine 按物理写速度排空；paused session 只在 1024 上限才阻塞，而每连接准入上限 64，正常路径到不了；`failPending` 置 `closed` 并关闭 `done` 后所有 waiter 立即返回 `ErrConnectionClosed`。前提是不变量“pipeline 64 < paused 1024”成立；一旦有人绕过 scheduler 直接写 normal，等待可能长期停在 1024 上限，直到 resume 或连接关闭。
- 当前兜底：控制帧调用方有 5 秒 ctx（SRV-13）；data/后台调用用 `context.Background()`，没有调用方超时，但有连接级 `writeTimeout`（5/10 秒）在物理写失败后 `failPending`；没有队列等待时长的单独诊断。
- 历史：`e712f64b`（2026-06-17）建立优先级 writer 与 Cond；`8d7eba66`（2026-08-01）给异步 notice 增加非阻塞 `tryEnqueue`；`d27ffcd6`（2026-12-03）把 paused session 从共享 64 配额拆出（1024）；此前 paused 队列满返回 `ErrOutputQueueFull`，`f572e8cc`（2026-12-05）改成阻塞并删除 urgent burst。`docs/projects/server/network.md` 已记录容量与阻塞语义。
- 归属：**A**。容量不变量必须保留；建议把“paused 队列深度 / 等待者数”加入 writer metrics。

### [SRV-02] writer 物理发送协程的空闲等待
- 位置：`sessionio/writer`，`PriorityWriter.run` → `nextRequest`（`w.ready.Wait()`）
- 等待形态：Cond 空闲等待
- 下游：writer 常驻 goroutine 自身
- 上游：任何入队、pause 状态变化、drop、close 都会广播；`closed` 后返回 nil 退出
- 上游是否干净：**是**。没有队列时等待是设计目标，不是阻塞下游；所有改变队列状态的操作都在同一把锁内 `Broadcast`。
- 当前兜底：`done` 通道 + `failPending`；无超时（不需要）。
- 历史：`e712f64b` 起；`f572e8cc` 删除 urgent burst 后 `nextRequest` 简化为 heartbeat → urgent → unpaused normal。
- 归属：**A**。

### [SRV-03] 物理 frame 写入与写 deadline
- 位置：`sessionio/writer`，`PriorityWriter.run` 的 `SetWriteDeadline` + `frame.WriteFrame`
- 等待形态：阻塞 socket 写
- 下游：所有入队者（间接）、连接读循环的停止路径
- 上游：对端 TCP 接收窗口 / 客户端或 storer 是否读取；本地 deadline
- 上游是否干净：**否，外部依赖**。客户端不读或链路停顿时只能靠 deadline 收口。
- 当前兜底：client-facing 与 storer link 的 `WriteTimeout = 10s`（`clientHeartbeatTimeout` / `storerLinkHeartbeatTimeout`）；gateway 的 storer-facing listener 用 `storerHeartbeatTimeout = 5s`。超时后 `failPending` → 关闭 `done` → `conn.Close()`；所有 pending RPC respCh 被关闭，runtime 在下一次读错误时停止。
- 历史：`0a1b9d7d`（2026-08-01）引入有界物理写与 `closePending`；`ca19527f` 起 client/storer 两套 write timeout 常量；语义是“整帧发送完成，不中途打断”，见 `docs/projects/server/network.md`。
- 归属：**C**。注意 66 KiB 帧 / 10 秒约等于 53 kbps，极慢链路会被判死；这是活性口径而不是延迟预算，文档需要写明。

### [SRV-04] writer 队列扫描与锁序
- 位置：`sessionio/writer`，`RewriteSessionNormalFrames`、`DropQueuedNormalPayload`、`SetSessionPaused`；`sessionio/writer/notice_gate.go`
- 等待形态：`sync.Mutex` 临界区（不是条件等待）
- 下游：lifecycle lane（renegotiate 改写、pause 置位）、notice 路径（close/data-changed）
- 上游：持锁者完成一次 O(normal) 扫描；`RewriteSessionNormalFrames` 的回调被约定为不允许阻塞或回调 writer
- 上游是否干净：**是**。临界区只做内存扫描；没有跨 goroutine 的条件等待，也没有 writer → 外部的回调。
- 当前兜底：无超时（临界区）；锁序固定为 `NoticeGate.mu → writer.mu`，writer 从不回调 NoticeGate。
- 历史：`e712f64b`；`8d7eba66` 引入 NoticeGate；`f572e8cc` 增加 renegotiate 改写。
- 归属：**A**。需要保持“rewrite 回调不得阻塞”的契约注释。

### [SRV-05] lane 控制响应入队
- 位置：`sessionio/lane/lifecycle.go`、`sessionio/lane/heartbeat.go`，`runtime.WriteResponsePayload`
- 等待形态：写队列满时进入 SRV-01 的 Cond 等待
- 下游：lifecycle / heartbeat lane 协程
- 上游：writer.run 排空；所有这些响应的 opcode 都被 `IsUrgentControlPayload` 判为 urgent/heartbeat，走 16/4 的独立队列，不与 normal 抢
- 上游是否干净：**是**。urgent 永远优先于 normal，且 lane 响应不会落到 normal；物理写由 SRV-03 的 deadline 收口。
- 当前兜底：SRV-03 的 5/10 秒物理写；5 秒控制预算只覆盖请求处理，不覆盖响应入队。
- 历史：`76fb2494`（2026-06-17）urgent control；`ae0281c6`（2026-12-03）所有控制帧走 urgent；`f572e8cc` 删除 burst 让步。
- 归属：**A**。

### [SRV-06] 连接阻塞读与心跳 watchdog
- 位置：`sessionio/read_loop.go`（`frame.ReadFrameInto`）；`gateway/storer/link_runtime.go` 的 `serveFrames`；`heartbeat/watchdog.go`
- 等待形态：阻塞 socket 读 + 定时 watchdog
- 下游：读循环 / serveFrames 协程
- 上游：对端发帧或关闭连接；本端 watchdog 在超时后 `conn.Close()`
- 上游是否干净：**否，外部依赖**。对端静默时必须由本地活性定时器收口。
- 当前兜底：client-facing `clientHeartbeatTimeout = 10s`；storer link `storerLinkHeartbeatTimeout = 10s`；gateway 的 storer-facing 连接由自身 `startHeartbeat`（5 秒间隔、5 秒 round trip 超时）在失败时关闭连接。watchdog 的 errCh 缓冲 1，不会因为无人接收而卡住。
- 历史：`heartbeat/watchdog.go` 由 `ca19527f`/`526b6afa` 一带统一；`0a1b9d7d` 与 `6f139f17` 补齐连接关闭与 Hello/accept 上界。
- 归属：**C**。语义：不是读超时，而是“对端心跳停止 → 连接判死”；数据面仍在等待普通帧时由 watchdog 关闭连接作为最终出口。

### [SRV-07] 读循环的 data 准入槽（背压）
- 位置：`sessionio/read_loop.go`，`dataSlots <- struct{}{}`，容量 `dataPipelineCapacity = 64`
- 等待形态：channel 发送（有界队列背压）
- 下游：读循环
- 上游：`runDataScheduler` 在 completion 分支执行 `<-slots`；completion 由 data worker 在 handler 返回且响应入队后发送
- 上游是否干净：**条件性**。正常情况下 8 个 worker 会完成并释放槽；worker 完成依赖 handler（SRV-21/34）和响应入队（SRV-01）。handler 若被无界外部依赖卡住（storage、storer 响应），槽不会释放；close barrier（SRV-16）会把这一等待放大成 R1/P1。读循环的 `select` 同时监听 `r.done`，runtime 停止必然返回。
- 当前兜底：`r.done`；无超时（有意的有界队列语义）。
- 历史：`35e11e4b`（2026-08-01）按 session 调度；`be8221e0`（2026-11-17）把 worker 从 2 扩到 8；`af64f55c` 拆分 read/scheduler/writer。`docs/projects/server/network.md` 写明“队列满时读循环阻塞在准入槽上，不隐式 drain”。
- 归属：**A**（依赖 SRV-16 的 close barrier 收束与 SRV-21/34 的 D 契约）。

### [SRV-08] 读循环向 data 通道投递
- 位置：`sessionio/read_loop.go`，`data <- dataIngress{...}`，容量 64
- 等待形态：channel 发送
- 下游：读循环
- 上游：`runDataScheduler` 的 `<-payloads`；scheduler 无其它阻塞点（dispatch 只向空闲 worker 的非满 channel 发送）
- 上游是否干净：**是**。scheduler 常驻且每轮先 dispatch，再在 done/payloads/completions 上 select；`r.done` 关闭时读循环退出。停止路径会 `<-dataSlots` 回补已占槽。
- 当前兜底：`r.done`。
- 历史：`35e11e4b`；`bfd21694` 引入 `dataIngress.admittedBeforeClose`；`ec0abb70` 增加 `admittedBeforePause`。
- 归属：**A**。

### [SRV-09] 读循环向控制 lane 投递
- 位置：`sessionio/read_loop.go`，`target <- control`；heartbeat lane 8、lifecycle lane 16
- 等待形态：channel 发送
- 下游：读循环
- 上游：lane goroutine 消费。heartbeat lane 的 handler 只做 Mark + 成功响应；lifecycle lane 的 handler 可能做远程调用（SRV-10/11）或等待（SRV-12/18）
- 上游是否干净：**条件性**。heartbeat 方向干净；lifecycle 方向不干净：无界 handler 会让 16 槽填满，读循环停止读取，close notice/heartbeat 都进不来。`r.done` 是唯一保证的出口。
- 当前兜底：`r.done`；没有 lane 队列深度/最老帧年龄的诊断。
- 历史：`b641bf0c`（2026-08-01）引入 lane 分离；`ec0abb70` 把 pause 标记放到读循环；`f572e8cc` 增加 admission observer。
- 归属：**A**，但其上游缺陷由 SRV-10/11/12 承担；修完 B 类后本项才真正干净。

### [SRV-10] lifecycle lane 上的 SessionOpen 远程等待（无 deadline）
- 位置：`gateway/client/session/opener.go` `HandleSessionOpen` → `routeapi.RouteSessionProxy.Open` → `gateway/storer/data_plane.go` `dataPlane.Open` → `connection.roundTripUrgentControl` → `roundTripWithPriorityContext(context.Background(), timeout=0)`
- 等待形态：pending respCh + `select`（respCh / ctx.Done(Background 永不触发) / timeoutCh(nil)）
- 下游：client 连接的 lifecycle lane → 读循环 → 该 client 连接上的所有业务
- 上游：gateway 的 storer 侧 `serveFrames` 收到 `SessionOpen` 响应并 `handleResponse`；或链路关闭时 `closePending` 关闭 respCh
- 上游是否干净：**否**。`Open` 用的是 `context.Background()`、`timeout=0`，唯一的间接出口是 gateway 自己 `startHeartbeat` 的 5 秒 round trip 失败关闭整条链路。若 storer 的 heartbeat lane 正常应答、lifecycle lane 卡住（例如 storer 的 renegotiate 等待、或实现缺陷），这条 open 永远不会返回。`State.openInFlight` 会一直保持，connection 生命周期无法前进。
- 当前兜底：**都没有**。没有 ctx、没有 timer、没有单请求诊断；只有整条链路心跳失败这一条外部路径。
- 历史：`bfd21694`（2026-08-01）给 data 增加了可取消 ctx 与 `ContextRouteSessionProxy`，但 Open 保留 Background；`6f139f17`（2026-12-03）只增加了 session ownership，未触及 Open 的等待。此前审计和文档没有把 Open 与 describe 的 lifecycle 占用列成等待点。
- 归属：**B**。这是 P1 链的根因之一，也是唯一能让 gateway client 连接永久卡在 open 阶段的路径。

### [SRV-11] lifecycle lane 上的 SessionDescribe 远程等待（无 deadline）
- 位置：`gateway/client/session/opener.go` `HandleDescribe` → `handleProxyRoundTrip` → `RouteSessionProxy.RoundTrip` → `gateway/storer/data_plane.go` `roundTrip(context.Background(), ...)`
- 等待形态：同 SRV-10 的 pending respCh 等待
- 下游：lifecycle lane、读循环、该 client 连接
- 上游：storer 的 `handleSessionDescribe`（本地 metadata 查询，正常很快）→ `serveFrames` 的 `handleResponse`
- 上游是否干净：**否**。Describe 走的是非 context 路径；`handleFrameContext` 里的 `HandleDescribeContext` 分支只对 data worker 路径生效，lifecycle lane 用的是 `HandleFrame`。正常 storer 很快返回，但这仍是“靠对端实现保证”而不是本地保证；storer lifecycle 卡住时无界。
- 当前兜底：没有。与 SRV-10 相同，只有整条链路心跳失败。
- 历史：`a078838a`/`ca19527f` 拆分 route proxy 时形成；`ae0281c6` 增加了 `RoundTripContext`，但只接给了 data 路径；文档（`docs/projects/server/network.md`）只写了 data 的 context 取消。
- 归属：**B**。与 SRV-10 同一修法，见 B-1/B-2。

### [SRV-12] gateway pause 的 enqueue barrier 等待
- 位置：`gateway/client/handler.go` `handleSessionControl` → `enqueueBarrier.Wait(ctx, sessionID)`；`gateway/client/enqueue_barrier.go`
- 等待形态：`sync.Mutex` + per-session `idle` channel + 5 秒 ctx
- 下游：client 连接的 lifecycle lane（pause handler）
- 上游：每个 `admittedBeforePause` data 请求的 ticket 在 `gateway/storer/rpc_client.go` 的 `WritePayloadContext` 返回后（或本地 adapter round trip 后）`complete`；若请求根本没到 writer，`handler.handleFrameContext` 的 `defer ticket.RequestEnqueued()` 兜底；入队失败也上报
- 上游是否干净：**条件性**。正常路径干净：ticket 在等待 storer 响应之前完成，barrier 不等响应；入队失败和 handler 提前返回都有兜底。**不干净的部分**：barrier 不感知 session close。若 close notice 已经让未启动的 data task 停在 close barrier 上，这些 task 永远不会创建 ticket，而能关闭 close barrier 的 lifecycle lane 又排在 pause handler 后面，形成 R1。上游修复前只能靠 5 秒预算。
- 当前兜底：`controlRequestBudget = 5s`；超时返回 session 级 `0x1201`，复位 writer gate，不关闭连接（与 storer round trip 超时的行为不同）。
- 历史：`f572e8cc`（2026-12-05）引入 barrier、ticket 与 5 秒预算。引入时 `BindRuntime` 用 `barrierFor` 取不到生产连接（生产连接不经过 `NewConnectionState`），barrier 实际为 nil、`Wait` 直接返回 true；当前工作区的 `ensureBarrier` 修复了绑定，`pause_production_test.go`（未跟踪）覆盖真实连接路径。历史审计没有提过“barrier 与 close 屏障互等”。
- 归属：**B**。5 秒不是收束，只是出口；应让 `beginSessionClose` 同时释放该连接的 enqueue barrier（见 B-3）。

### [SRV-13] lifecycle 上的 pause/resume/renegotiate 远程 round trip
- 位置：`gateway/client/handler.go` `handleSessionControl` → `context.WithTimeout(controlRequestBudget)` → `Opener.HandleSessionControlContext` → `gateway/storer/data_plane.go` `roundTripWithContext`
- 等待形态：pending respCh + `select`（respCh / ctx.Done / 无 timer）
- 下游：lifecycle lane、client 控制请求
- 上游：storer 的 lifecycle handler 响应；5 秒 ctx
- 上游是否干净：**条件性**。超时一定会返回，但返回的是 `ctx.Err()`；`lane.RunLifecycle` 判定它不是 `ErrSessionScoped`，于是 `runtime.Stop(err)` 关闭**整个 client 连接**，而不是只拒绝该 session。client 自己的 5 秒预算也会 drop 连接，所以外部看到的结果一致；但服务端没有把“session 级超时”表达出来。
- 当前兜底：5 秒 ctx；超时 → 连接停止。
- 历史：`ae0281c6`（2026-12-03，第四轮审计）引入 `controlRequestBudget` 并把代理 deadline 与 client 预算对齐；`ec0abb70` 删除了 pause 本地排空，预算只覆盖 storer round trip；`f572e8cc` 让 pause 走 normal 车道。审计还记录“控制预算起点不覆盖 lane 排队时间”（P2），即 5 秒从 handler 开始执行算，不是从帧读入算。
- 归属：**C**。必须保留超时；语义需要写清：超时等价于连接死亡，client 同样会 drop。

### [SRV-14] 认证失败的固定延迟
- 位置：`gateway/client/auth/authenticator.go` `HandleAuthFinish` 的 `a.sleep(a.randomDelay())`（2..5 秒）
- 等待形态：`time.Sleep`（占用 lifecycle lane）
- 下游：同一连接的后续 lifecycle 帧
- 上游：定时器
- 上游是否干净：**是**。延迟有界 2..5 秒，之后必然返回错误响应；不会等待其它协程。
- 当前兜底：`MinAuthFailDelay = 2s`、`MaxAuthFailDelay = 5s`。
- 历史：认证实现早期引入；`docs/projects/server/network.md` 写明失败路径随机 2..5 秒。
- 归属：**A**（有界，但会占 lane；如果要改善，应把 sleep 挪出 lane 或改为连接级一次性惩罚）。

### [SRV-15] data scheduler 的 dispatch 与 select
- 位置：`sessionio/data_scheduler.go` `runDataScheduler` / `dispatchDataTask`
- 等待形态：`select`（done / payloads / completions）；`workers[index] <- task` 只对 `busy[index]==false` 的 worker 发送，channel 容量 1
- 下游：scheduler 协程
- 上游：读循环（payloads）、data worker（completions）、runtime stop（done）
- 上游是否干净：**是**。scheduler 每轮先把所有可运行任务 dispatch 完，再阻塞在三个来源上；completions 容量 8 等于 worker 数，每个 worker 同时最多一个 outstanding，因此 completion 发送不会永久阻塞；dispatch 的发送不会命中满 channel。
- 当前兜底：`r.done`；accounting mismatch 会 `r.stop`。
- 历史：`35e11e4b`（2026-08-01）引入 per-session 队列与单飞写；`af64f55c` 拆出 scheduler；`ec0abb70` 删除 `idleRequests` 通道。
- 归属：**A**。

### [SRV-16] data worker 的 close barrier 等待
- 位置：`sessionio/data_scheduler.go` `runDataWorker`；`sessionio/close_barrier.go`
- 等待形态：per-session `done` channel + `r.done`
- 下游：data worker
- 上游：`lane.RunLifecycle` 处理完 close notice 后调用 `FinishSessionClose`，`finishSessionClose` 关闭 `state.done`；runtime stop 关闭 `r.done`
- 上游是否干净：**条件性**。close notice 由读循环先 `beginSessionClose` 再投递 lifecycle，所以即使 lifecycle 暂时忙，barrier 已经登记；正常情况 lifecycle 会处理到它。若 lifecycle 被 SRV-10/11/12 的等待占住，close 的 finish 被推迟，worker 和准入槽一起停住（R1/P1）。close handler 本身不等待（gateway 只做 registry.Close + 非阻塞 notice；storer 只做 sessions.Close 标记），因此生命周期 handler 正常时上游是干净的。
- 当前兜底：`r.done`（runtime stop 时 worker 退出）；无超时。
- 历史：`bfd21694`（2026-08-01）引入 close barrier 与 data worker 阻塞；`6f139f17`（2026-12-03）补齐 `dataPending` 与 barrier 回收；`f572e8cc` 加入 `WaitSessionDataIdle`。`docs/projects/server/network.md` 写明“data worker 在调用 handler 前等待 barrier”。
- 归属：**A**（前提是 B 类 lifecycle 修复完成；否则它只是 R1 的受害者）。

### [SRV-17] data worker 的 completion 投递
- 位置：`sessionio/data_scheduler.go` `runDataWorker`，`completions <- task`（容量 `dataWorkerCapacity = 8`）
- 等待形态：channel 发送 + `r.done`
- 下游：data worker
- 上游：scheduler 的 `<-completions`；completions 容量等于 worker 数，每个 worker 只有一个 outstanding task
- 上游是否干净：**是**。scheduler 只在 dispatch 循环之后短暂处理，buffer 足以吸收所有 worker 的完成；停止时 `r.done` 分支退出。
- 当前兜底：`r.done`。
- 历史：`35e11e4b`；`be8221e0` 把 worker 数提到 8。
- 归属：**A**。

### [SRV-18] storer renegotiate 前的 `WaitSessionDataIdle`
- 位置：`storer/gateway/link/data_plane_handler.go` `handleCompactRenegotiate`；`sessionio/runtime.go` `WaitSessionDataIdle`；`sessionio/close_barrier.go`
- 等待形态：per-session idle channel + `r.done`
- 下游：storer link 的 lifecycle lane
- 上游：`completeSessionDataTask` 在最后一个 admitted task 完成时关闭 idle；`beginSessionClose` 在读循环读到 close notice 时唤醒 waiter；`stop` 关闭 `r.done`
- 上游是否干净：**是（按用户定夺）**。data task 只依赖 worker、writer、storage，不依赖 lifecycle lane，所以 renegotiate 持有 lane 不会阻塞 data task 前进；close 已开始或 runtime 停止都会让 waiter 返回 false，调用方不安装版本并按 session 级失败返回，lane 继续处理 close notice。剩下的前提是 data task 最终完成：storage I/O 按 SRV-34 的 D 契约，writer 入队按 SRV-01。
- 当前兜底：**没有超时**（用户已定：唯一出口是 dataPending 归零、close 已开始、runtime 停止）；也没有 waiter 计数/最老等待时长诊断。
- 历史：`fceed1ea`（2026-11-13）首次引入 `WaitSessionIdle`，storer 侧超时 4 秒；`7082e865`（2026-11-13）gateway 侧 4 秒；`38f99656`（2026-11-14）改为 pause 前等 idle；`ae0281c6`（2026-12-03）把 gateway 预算统一成 5 秒；`ec0abb70`（2026-12-04）删除 pause 的 `WaitSessionIdle` 和 `0x1205` 排空超时；`f572e8cc`（2026-12-05）为 renegotiate 重新引入无超时的 `WaitSessionDataIdle`，但未做 close-aware；当前工作区补上 `beginSessionClose` 唤醒与复查，`close_renegotiate_test.go` 覆盖。协议文档 `client-gateway.md`/`gateway-storer.md` 已写 close-aware 语义。
- 归属：**D**（用户已定，不设超时）；诊断覆盖见 A-6。

### [SRV-19] renegotiate 在检查 Paused 之前先等 data idle
- 位置：`storer/gateway/link/data_plane_handler.go` `handleCompactRenegotiate`；`storer/gateway/data_plane_semantics.go` `Renegotiate`
- 等待形态：同 SRV-18 的等待，但发生在 `Paused` 判断之前
- 下游：storer lifecycle lane
- 上游：dataPending 归零；但协议规定 Active 状态应立即返回 `0x1205`
- 上游是否干净：**否**。对 Active session 发 `CompactRenegotiate`（协议违规或状态竞态）时，代码先 `WaitSessionDataIdle`，再在 `Renegotiate` 里检查 `paused`。持续数据流下 `dataPending` 可以长期不归零（不是累计计数，但 64 个在途任务持续被填满），lifecycle lane 会被一个必败请求长期占住，close notice 排在后面。正确顺序是先用 `Paused` 或 `Manager.Get` 判断状态，非 Paused 立即返回 `ErrSessionActive`。
- 当前兜底：只有 close/runtime stop 唤醒（SRV-18 的出口）；没有 Active 快路径。
- 历史：`f572e8cc` 引入 `WaitSessionDataIdle` 时就是先等后判；`ec0abb70` 之后 `Renegotiate` 保留 paused 检查，但调用顺序未调整。文档只写“只在 Paused 时成功”，没有写等待顺序。
- 归属：**B**。修法：把 paused 检查提到等待之前；见 B-4。

### [SRV-20] session manager 的 Close 不等待 inFlight
- 位置：`session/manager.go` `closeLocked` / `endIO`；`storer/session/service.go` `Close` / `CloseConnection`
- 等待形态：无（Mutex 临界区 + 引用计数延迟删除）
- 下游：close 调用方（storer close notice、link 结束）
- 上游：每个 `IOLease.Release` 递减 `inFlight`，归零时删除记录
- 上游是否干净：**是**。close 只置 `Closing=true`，不 join、不等待；`BeginIO` 在此后返回 `ErrSessionUnavailable`；记录由最后一个 lease 释放。因此不存在“close 等 I/O、I/O 等 close”的环。需要写进契约的是：`Close` 返回时 map 里可能仍有 `Closing` 记录，直到 I/O 释放。
- 当前兜底：无（不需要）。
- 历史：`5a838f85`（2026-11-13）pause/resume 与 session manager；`6f139f17`/`d27ffcd6` 调整 close 语义。
- 归属：**A**（这是“没有等待”的关键设计点，必须保持）。

### [SRV-21] gateway→storer 数据面响应等待
- 位置：`gateway/storer/data_plane.go` `roundTripDataContext`；`gateway/storer/rpc_client.go` `roundTripWithPriorityContext`
- 等待形态：pending respCh + `select`（respCh / ctx.Done / 无 timer）
- 下游：gateway data worker（read/write 转发）
- 上游：storer 的 data worker 处理完后由 storer 的 writer 发响应，gateway 的 `serveFrames` 收到并 `handleResponse`；链路关闭时 `closePending` 关闭 respCh；client 连接关闭时 runtime ctx 被取消
- 上游是否干净：**按既定口径：是（数据面不做超时等待）**。慢链路/大读无法用固定超时测量；活性由链路心跳负责，回收由 client 连接关闭或 session close 负责。ctx 来自 client runtime（`handleDataPayload` 传入 `r.ctx`），所以 client 断开或 runtime stop 会让等待返回 ctx 错误。
- 当前兜底：无单请求超时；链路心跳 5 秒（gateway `startHeartbeat`）失败会关闭整条链路；client 连接关闭/done 取消 ctx。
- 历史：`bfd21694`（2026-08-01）引入 ctx 取消与 `ContextRouteSessionProxy`；`9987d3c7`/`ae0281c6` 把 data 走 context 路径；`docs/tmp` 与 memory 的口径是数据面不设超时（“慢链路大读无法测量；活性靠心跳，回收靠关闭会话”）。
- 归属：**D**。契约：等待只在响应到达、链路关闭、client 连接/runtime 停止时结束；不引入每请求超时。诊断需要“pending 最老请求年龄”。

### [SRV-22] gateway→storer writer 的每请求入队
- 位置：`gateway/storer/rpc_client.go` `roundTripWithPriorityContext` 的 `WritePayloadContext` / `WriteUrgentControlContext`
- 等待形态：SRV-01 的 writer Cond；ctx 可取消
- 下游：gateway data worker / lifecycle lane
- 上游：writer.run 排空；`failPending`；ctx 取消（data 的 client runtime ctx；控制的 5 秒；Open/心跳的 Background）
- 上游是否干净：**条件性**。控制帧有 5 秒 ctx；data 帧由 client runtime ctx 取消；Open 用 Background，只能靠 writer 的物理写超时（10 秒）或链路关闭。正常路径 writer 会排空。
- 当前兜底：物理写 10 秒；控制 ctx 5 秒；Open 无。
- 历史：`0a1b9d7d` 引入写超时与 `closePending`；`f572e8cc` 在这里上报 enqueue observer。
- 归属：**A**（Open 的无界部分由 SRV-10 承担）。

### [SRV-23] gateway storer 链路的心跳 round trip
- 位置：`gateway/storer/rpc_client.go` `startHeartbeat` / `roundTripUrgentControlWithTimeout`
- 等待形态：ticker + pending respCh + `time.NewTimer(timeout)`
- 下游：per-connection 心跳 goroutine
- 上游：storer 的 `handleLinkHeartbeat` 响应；timer 5 秒
- 上游是否干净：**是**。timer 一定触发；失败时 `conn.Close()` 并退出 goroutine；`stopHeartbeat` 由 `closePending` 关闭。
- 当前兜底：`storerHeartbeatTimeout = 5s`（gateway 配置常量），间隔 5 秒。
- 历史：`c529d6d2`（2026-06-16）引入 gateway-storer hello；`0a1b9d7d` 补齐有界 round trip 与 pending 关闭；`2b9e8d55` 整理连接索引。
- 归属：**A**（外部失败由 C 类 timer 收口）。

### [SRV-24] gateway storer 侧 serveFrames 的读响应与写错误帧在同一协程
- 位置：`gateway/storer/link_runtime.go` `serveFrames`
- 等待形态：读循环；遇到非法/错误帧时 `WriteResponsePayload` 进入 SRV-01
- 下游：该 route connection 的所有 pending RPC
- 上游：writer.run 排空；物理写 5 秒 deadline；正常数据响应不经此路径（只走 `handleResponse`，非阻塞）
- 上游是否干净：**条件性**。正常路径只有 register/错误响应会写，队列压力很小；若 writer 被物理写阻塞，serveFrames 会停止读取 storer 响应，pending RPC 全部等不到结果，直到 write deadline 关闭连接。它是“读写同协程”的耦合，但被 5 秒 deadline 收口。
- 当前兜底：storer-facing write timeout 5 秒。
- 历史：`a078838a`（2026-05-19）拆分 storer link runtime；`0a1b9d7d` 引入有界写。
- 归属：**A**（保留；若要更干净，可把错误响应入队移到独立协程）。

### [SRV-25] gateway storer 链路关停的 join
- 位置：`gateway/storer/link_runtime.go` `linkRuntime.Serve`
- 等待形态：`<-done`（serveFrames）+ `<-noticeDone`（notice worker）
- 下游：per-connection 协程 / listener
- 上游：ctx 分支先 `conn.Close()` 再 `<-done`；serveFrames 的阻塞读被关闭解锁；`close(notices)` 后 notice worker 排空剩余 notice 退出
- 上游是否干净：**是**。notice worker 的处理链（registry → client handler → NoticeRuntime → `Try*` 非阻塞入队）不会等待下一个 notice 或 writer 空间；最坏是 mutex 竞争。
- 当前兜底：ctx / done；无额外超时。
- 历史：`a078838a`；`8d7eba66` 把 notice 改成非阻塞；`6f139f17` 增加 Hello/accept 上界。
- 归属：**A**。

### [SRV-26] gateway storer 的 route notice 队列
- 位置：`gateway/storer/link_runtime.go` `enqueueRouteNotice`（容量 `routeNoticeQueueCapacity = 32`）
- 等待形态：**非阻塞** `select default`；满则返回 `errRouteNoticeQueueFull`
- 下游：serveFrames
- 上游：不适用（无等待）
- 上游是否干净：**是（非阻塞设计）**。队列满会让 serveFrames 返回错误并关闭该 route connection，而不是阻塞读循环；这是 fail-fast，不是等待。
- 当前兜底：错误返回 + 连接关闭。
- 历史：`8d7eba66` 一带建立 notice 有界策略；`f572e8cc` 把 close notice 改成 urgent + `DropQueuedNormalPayload`。
- 归属：**A**（非等待点；记录它是为了证明 notice 路径不会形成环）。

### [SRV-27] storer→gateway 的拨号、TLS、Hello、Register
- 位置：`storer/gateway/link/runtime.go` `LinkRuntime.Run`；`register_client.go`；`bootstrap/client_tls.go`
- 等待形态：`DialContext`、TLS `HandshakeContext` + `SetDeadline`、阻塞 Hello 读写、register 响应 `SetReadDeadline`
- 下游：`storerLinkWorker.Run` 的重连循环
- 上游：gateway 接受连接/完成握手/回 Hello/回 register；本地 deadline
- 上游是否干净：**否，外部依赖**。必须显式超时，否则重连 worker 会永久卡在 bootstrap。
- 当前兜底：dial 5 秒（`gatewayDialTimeout`）、TLS+Hello 5 秒（`ClientTLSRuntime.Connect` 的 `handshakeTimeout`）、register 响应 5 秒（`defaultRegisterResponseTimeout`）；ctx 取消时 `connectionCloser` 关闭 conn。**明文 Hello 例外**见 SRV-28。
- 历史：`c529d6d2`（2026-06-16）引入 hello/register；`859bdbdc`（2026-07-12）TLS；`062c3780`（2026-07-18）统一 TLS bootstrap；`6f139f17`（2026-12-03）补的是 gateway 入站 Hello。
- 归属：**C**。超时后语义：本次连接失败，worker 按 5 秒间隔重连；bootstrap 错误是 fatal 还是可重试由 `IsBootstrapFatal` 区分。

### [SRV-28] storer 明文 Hello 没有本地 deadline
- 位置：`storer/gateway/link/runtime.go` `LinkRuntime.Run` 的 `bootstrap.ConnectClient(conn)`（非 TLS 分支）
- 等待形态：阻塞 `ReadHelloResponse` / `WriteHelloRequest`
- 下游：storer link worker 的重连循环
- 上游：gateway 返回 Hello 响应或关闭连接
- 上游是否干净：**否**。`ConnectClient` 不设置 deadline，也没有 ctx deadline；只有 `LinkRuntime.Run` 里的 cancellation goroutine 在 ctx.Done 时关闭 conn。只要进程 ctx 还活着、对端接受 TCP 后既不回 Hello 也不关闭连接，worker 就永久停在 bootstrap，不会进入 register/watchdog 阶段。TLS 分支有 5 秒 deadline，明文分支没有。
- 当前兜底：**都没有**（只有进程退出 ctx）。
- 历史：`c529d6d2`（2026-06-16）引入 gateway-storer 明文 Hello；`062c3780` 统一 TLS bootstrap 时给了 TLS 分支 deadline；`6f139f17`（2026-12-03）补了 gateway 入站 Hello 的 5 秒 deadline（`AcceptClientContext`），storer 出站明文路径未同步。第三/四轮审计只记录了“Hello 之后 register 前无读超时”。
- 归属：**B**。修法：明文分支使用 `ConnectClientContext` 或设置与 TLS 一致的 5 秒读写 deadline（见 B-5）。它属于外部依赖，但本地缺超时是明确缺陷，因此不归 C。

### [SRV-29] storer link runtime 关停的 join
- 位置：`storer/gateway/link/runtime.go` `LinkRuntime.Run`
- 等待形态：ctx/watchdog 分支 `runtime.Close()` 后 `<-done`
- 下游：`storerLinkWorker.Run` → `StorerRuntime.Run` 的 WaitGroup
- 上游：`runtime.stop` 关闭 `done`、取消 ctx、`writer.Close`、`conn.Close`；read loop 从阻塞读返回；lane/worker 通过 `done` 退出
- 上游是否干净：**是**。`runtime.Run` 是读循环，`conn.Close()` 必然解锁；它不等待 data worker 退出（worker 可能在 storage syscall 中，但 `Run` 本身已返回）。
- 当前兜底：ctx；无额外超时。
- 历史：`bfd21694`/`0a1b9d7d` 建立 close/done 结构；`6f139f17` 处理共享 conn race。
- 归属：**A**。

### [SRV-30] storer 重连循环与 StorerRuntime 的 WaitGroup
- 位置：`storer/role_runtime.go` `storerLinkWorker.Run` / `StorerRuntime.Run`
- 等待形态：`time.NewTimer(retryInterval)` + ctx；`sync.WaitGroup.Wait`；errCh 缓冲等于 link 数
- 下游：`StorerRuntime.Run` 的调用方（进程 main）
- 上游：link worker 在 ctx.Done 时返回；或 bootstrap fatal 返回错误；timer 5 秒
- 上游是否干净：**是**。ctx.Done 分支停止 timer 并返回；`LinkRuntime.Run` 的每个阶段都响应 ctx（SRV-27 的明文 Hello 用 conn 关闭响应 ctx）。错误路径下 `Run` 可能不等其它 link，但主进程随后退出，不属于挂死。
- 当前兜底：ctx；`storerLinkReconnectInterval = 5s`。
- 历史：`c529d6d2`；`859bdbdc`；`bfd21694` 之后稳定。
- 归属：**A**（但明文 Hello 的 SRV-28 会让这里的 ctx 之外多一条无界路径）。

### [SRV-31] client 连接关停的 join
- 位置：`gateway/client/connection/runtime.go` `ServeAcceptedConnection`
- 等待形态：ctx / watchdog 分支 `runtime.Close()` 后 `<-done`；done 来自 `runtime.Run()` 协程
- 下游：per-connection 协程
- 上游：`runtime.stop` 关闭 conn，read loop 从阻塞读/lane 发送/data 槽等待中通过 `done` 或读错误返回；`done` channel 容量 1
- 上游是否干净：**是**。读循环的每个阻塞点都带 `r.done` 分支；`writer.Close` 解锁 writer；`conn.Close` 解锁 socket 读。
- 当前兜底：ctx / watchdog；无额外超时。
- 历史：`b641bf0c`/`bfd21694` 建立；`6f139f17` 修共享 conn race。
- 归属：**A**。

### [SRV-32] listener 的并发上限信号量
- 位置：`bootstrap/limit_listener.go` `acquire` / `release`
- 等待形态：带缓冲 channel 信号量（1024）
- 下游：listener 的 Accept 循环
- 上游：每个 accepted conn 的 `Close()` 调用 `release`（`releaseOnce`）；`listener.Close()` 关闭 `done` 解锁 Accept
- 上游是否干净：**是**。所有服务路径都有 `defer conn.Close()`（client runtime 与 storer listener 均如此）；即使 handler panic，defer 仍释放。`LimitListener.Close` 同时解阻塞。
- 当前兜底：`done`；无超时。
- 历史：`6f139f17`（2026-12-03，第三轮审计）引入，防止 Hello 停滞堆积 goroutine/fd。
- 归属：**A**。

### [SRV-33] Core.Close 等待 dataChanged worker
- 位置：`storer/core.go` `Close` → `dataChangedWG.Wait`
- 等待形态：`sync.WaitGroup`
- 下游：`RoleRuntime.Close` / 进程退出
- 上游：关闭 `dataChangedStop`；worker 从 select 退出；若正在 `emitDataChanged`，notifier 链的每个调用都是非阻塞 `TryWrite*`（SRV-26/37）
- 上游是否干净：**是**。worker 最多处理一次当前 wake 就回到 select；notifier 不等待 writer 空间。
- 当前兜底：无（不需要）。
- 历史：`fec600ec` 一带引入 data changed；`8d7eba66` 改为非阻塞。
- 归属：**A**。

### [SRV-34] storage I/O 与 storage backend 锁轮询
- 位置：`storage/file/backend.go` `ReadAtContext` / `WriteAtContext` / `lockReadContext` / `lockWriteContext`
- 等待形态：`RWMutex` 的 1ms 轮询 + `ctx.Done`；真正的 `os.File.ReadAt/WriteAt` 阻塞 syscall
- 下游：storer data worker（read/write handler）、Describe（只读 metadata，不碰 I/O）
- 上游：当前持锁的 I/O 完成；ctx 取消只能打断“等锁”，不能打断已经进入的 syscall
- 上游是否干净：**否，外部依赖**。普通 `os.File` 不实现 `ReadAtContext`/`WriteAtContext`，Go 没有可移植的中断手段；持锁者在 syscall 中时，读者/写者只能等。
- 当前兜底：无超时（数据面既定口径）；`TryLock` 轮询每 1ms 检查 ctx；写成功后即使 ctx 已取消也按 committed 处理（`writeCommittedHook` 仍执行）。
- 历史：`7263ea47`（2026-08-01）起有 cancellable storage 测试；实现一直保留“等锁可取消、syscall 不可取消”的边界。`docs/projects/server/network.md` 的“storage I/O 取消范围”已写明。
- 归属：**D**。契约：不伪造取消；调用方不返回直到 backend 返回或持锁者可被 ctx 打断；连接关闭只保证停止排队和停止回传 response。

### [SRV-35] server bootstrap 的 TLS + Hello 预算
- 位置：`bootstrap/server_tls.go` `Accept`；`bootstrap/hello.go` `AcceptClientContext`；`gateway/storer/link_runtime.go` 的 `bootstrapCtx`
- 等待形态：`SetDeadline`、`HandshakeContext`、阻塞 Hello
- 下游：accepted connection 协程 / listener
- 上游：对端完成 TLS+Hello；本地 5 秒 deadline
- 上游是否干净：**否，外部依赖**。必须显式超时，否则 stalled peer 占住 fd 与 accept 槽。
- 当前兜底：`DefaultTLSHandshakeTimeout = 5s`，`DefaultHelloTimeout = DefaultTLSHandshakeTimeout`；server `Accept` 在入口设置一次绝对 deadline，TLS 与 Hello 共用；明文 `AcceptClientContext` 取 ctx deadline 与 5 秒的较早者；storer 入站 `bootstrapCtx` 5 秒。
- 历史：`6f139f17`（2026-12-03）补齐明文 Hello 与 accept 上界；C5 的客户端共享预算在 `f572e8cc`（2026-12-05）落地，`transport.md` 已改为“TCP/TLS/Hello 共用一个 5 秒 bootstrap deadline”。用户已定：C5 属于已定结论，不重复深挖。
- 归属：**A**（C5 已定；这是 C 类外部依赖的既有超时覆盖）。

### [SRV-36] Gateway Runtime.Run 的监听关停
- 位置：`gateway/runtime.go` `Run`
- 等待形态：`select`（ctx.Done / errCh）；不 join accepted connection 协程
- 下游：进程 main
- 上游：ctx（signal）或 listener 错误
- 上游是否干净：**是**。ctx.Done 关闭两个 listener，`Run` 直接返回；accepted connection 协程各自持有同一个 ctx，在 `ServeAcceptedConnection` 内自行 `runtime.Close()`。这里有意不 join，进程退出即丢弃；不存在“等连接协程退出”的等待。
- 当前兜底：ctx；errCh 缓冲 2 + `sync.Once`，不会因无人接收阻塞。
- 历史：早期 gateway runtime；`a078838a` 拆分后保持。
- 归属：**A**（关停契约：`Run` 返回不代表所有连接协程已退出；进程退出路径不等待它们）。

### [SRV-37] NoticeGate 与 closePending 的非阻塞设计
- 位置：`sessionio/writer/notice_gate.go`；`gateway/storer/rpc_client.go` `closePending` / `watchWriter`
- 等待形态：`sync.Mutex` 临界区；关闭 pending channel（无阻塞）
- 下游：notice 调用方（route disconnect、data changed）、RPC waiter
- 上游：gate 持锁者只做 `TryWrite*`/`DropQueued*`；`closePending` 在 `pendingMu` 内关闭所有 channel，唤醒 waiter
- 上游是否干净：**是**。回调被明确约束为“只做非阻塞入队”；`handleResponse` 在锁内取出 channel、锁外发送（缓冲 1），不会与 `closePending` 双关；waiter 等到 closed channel 或 ctx。
- 当前兜底：`Try*` 返回错误；严重时 `Runtime.Close`。
- 历史：`8d7eba66`（2026-08-01）引入 NoticeGate 与非阻塞 notice；`0a1b9d7d` 引入 closePending；`f572e8cc` 让 close notice 先 drop data-changed 再 urgent 入队。
- 归属：**A**（非等待点；它的非阻塞性是多条链不形成环的前提）。

## 4. 按归属分组的行动计划

### B 类：先修上游

| 编号 | 要修的上游 | 具体动作 | 验收 |
| --- | --- | --- | --- |
| B-1 | `SRV-10` SessionOpen 的 lifecycle 远程等待 | 给 `Opener.HandleSessionOpen` / `DataPlane.Open` 传入有 deadline 的 ctx（与控制帧同级，建议 5 秒，超时按 session 级失败返回而不是关连接）；或在 lifecycle lane 上把 open 移到独立 goroutine 并把结果投回 lane | storer 不应答 open、但仍回答 LinkHeartbeat 时，gateway 在预算内返回错误且连接不永久停在 open 阶段 |
| B-2 | `SRV-11` SessionDescribe 的 lifecycle 远程等待 | 让 lifecycle 路径也走 `RoundTripContext`（或 `HandleDescribeContext`），复用同一预算；不要只修 data 路径 | 同上，describe 不阻塞后续 close notice |
| B-3 | `SRV-12` pause enqueue barrier 不感知 close | `beginSessionClose` 除唤醒 `dataIdleWaiters` 外，还要让该连接的 `enqueueBarrier` 立即对所有等待者返回（新增 `Release(sessionID)` 或 close-aware `Wait`）；pause handler 在 false 时复位 writer gate | 构造“pause 未完成 + close notice + 未启动 data task”交错，5 秒内不依赖超时即可继续处理 close |
| B-4 | `SRV-19` renegotiate 先等后判 Active | 在 `handleCompactRenegotiate` 先查 `Paused`（`sessions.Paused` 或等价快照），非 Paused 直接返回 `ErrSessionActive`，再进入 `WaitSessionDataIdle` | Active 状态下 `CompactRenegotiate` 立即 `0x1205`，不占 lifecycle lane |
| B-5 | `SRV-28` storer 明文 Hello 无本地 deadline | 新增 `bootstrap.ConnectClientContext(ctx, conn)` 或在该分支设置与 TLS 一致的 5 秒读写 deadline；失败按 bootstrap fatal 处理 | 对端接受 TCP 后不回 Hello，storer 在 5 秒内失败并进入重连 |

B 类的共同点：五条都不需要新协议字段，只需把“无界等待”改成“由本地预算或状态判断推进”。修完后 `SRV-09`/`SRV-16` 的条件性前提才成立，P1 和 R1 才会真正消失。

### D 类：写下契约

| 编号 | 契约 |
| --- | --- |
| D-1 `SRV-18` | `WaitSessionDataIdle` 不设任意超时。只有三个出口：`dataPending == 0`；该 session 的 close barrier 已开始（waiter 复查后返回 false）；runtime 停止。返回 false 表示“不要安装版本”，调用方必须按 session 级失败应答，不能重试成连接级错误。 |
| D-2 `SRV-21` | gateway→storer 数据面请求不设每请求超时。慢链路大读无法用固定预算衡量；活性由链路心跳（5 秒 round trip + 10 秒 watchdog）保证，回收由 client 连接关闭/runtime stop 或 session close 保证。请求 pending 必须有年龄诊断。 |
| D-3 `SRV-34` | storage I/O 不伪造取消。等锁阶段响应 ctx；进入 `os.File` syscall 后不可中断。连接关闭只保证停止排队和停止回传 response；已提交的写仍执行 `writeCommittedHook`。 |

D 类需要在 `docs/projects/server/network.md` 的对应段落保持与代码一致，并在 metrics/诊断里给出“最老等待”而不是只有计数。

### A 类：补诊断覆盖

| 编号 | 诊断 |
| --- | --- |
| A-1 `SRV-01`/`SRV-02`/`SRV-05` | writer 快照增加 paused session 队列深度、各 lane 等待者数、`normal` 最老帧年龄；现有 `UrgentQueueWaitMax` 保留 |
| A-2 `SRV-07`/`SRV-09` | 增加 data 准入槽占用、lifecycle/heartbeat lane 深度、最老控制帧等待时长；lane 阻塞时能看出是哪个 opcode 占住 |
| A-3 `SRV-16`/`SRV-18` | 增加每 session close barrier 等待者数、`dataPending`、data idle waiter 数与最老等待时长；`WaitSessionDataIdle` 的 false 原因（idle/close/stop）计数 |
| A-4 `SRV-10`/`SRV-11` | 远程 open/describe 单独计时并记录 opcode；当前 `ControlReadToHandlerMax` 只覆盖到 handler 开始，不覆盖 handler 内的远程等待 |
| A-5 `SRV-21` | pending RPC 增加计数与最老请求年龄；这是数据面 D 契约唯一可观测的“卡在哪” |
| A-6 `SRV-25`/`SRV-29`/`SRV-31` | 关停路径增加 done/noticeDone/worker join 的阶段日志（debug 预算），release 不引入超时 |

A 类不需要改等待语义，只需要在 debug 下能非阻塞看到阶段；这与 YDDR 的 budget probe 口径一致。

### C 类：保留并写清“为什么必须超时 / 超时后语义”

| 编号 | 为什么必须超时 | 超时后语义 |
| --- | --- | --- |
| C-1 `SRV-03` | 客户端/storer 不读时，socket 写会永久占住 writer 协程和整个输出队列 | `failPending` + `conn.Close`；连接判死，所有 pending RPC 关闭，session 由各上层按连接失效回收 |
| C-2 `SRV-06` | 对端静默但 TCP 未断时，阻塞读会永久占住读循环 | heartbeat watchdog 关闭 conn；连接判死，读循环返回 |
| C-3 `SRV-13` | 控制帧必须落在 client 的 5 秒预算内，否则 client 会 drop 整个连接 | gateway `runtime.Stop` 关闭连接；语义等价于连接死亡，不是 session 级 `0x1201` |
| C-4 `SRV-27` | 拨号/TLS/Hello/register 没有本地超时会让重连 worker 永久卡住 | 本次连接失败，按 5 秒间隔重连；bootstrap fatal 则退出进程并打印“疑似不是正常的 gateway” |

C 类不建议扩大：数据面的等待保持 D，不要因为“怕卡”而给大读加超时。

## 5. 与其他文档的交叉引用

- `docs/protocols/network/client-gateway.md`
  - `SessionPause`：pause 前的 enqueue barrier、5 秒预算、超时返回 `0x1201`；与 `SRV-12` 对应。
  - `CompactRenegotiate`：close-aware 的 data 排空、只由 close/stop 触发失败；与 `SRV-18`/`SRV-16` 对应。
  - `SessionCloseNotice`：终止型控制帧；与 `SRV-25`/`SRV-37` 对应。
- `docs/protocols/network/gateway-storer.md`
  - `SessionPause` 走 normal、resume/renegotiate 走 urgent；barrier 只看入队不等响应；与 `SRV-12`/`SRV-22` 对应。
  - storer 侧 `dataPending` 等待的两个出口（归零 / close 已开始 / runtime 停止）；与 `SRV-18` 对应。
  - `StorerRegister` 与 heartbeat；与 `SRV-23`/`SRV-27` 对应。
- `docs/protocols/network/transport.md`
  - bootstrap 共用一个 5 秒 deadline（C5）；与 `SRV-35` 对应。
  - transport 不做请求配对、队列、pause；与 `SRV-08`/`SRV-09` 的职责边界对应。
- `docs/projects/server/network.md`
  - “当前连接层发送优先级约定”：队列容量、worker 数、paused 队列阻塞、barrier 绑定；与 `SRV-01`/`SRV-05`/`SRV-12` 对应。
  - “运行时结构”：close barrier、data admission、`WaitSessionDataIdle`、scheduler 停止条件；与 `SRV-07`/`SRV-09`/`SRV-16`/`SRV-18` 对应。
  - “storage I/O 取消范围”：与 `SRV-34` 的 D 契约一致。
  - “route / connection / session 清理”：与 `SRV-20`/`SRV-25`/`SRV-31` 对应。
- `docs/tmp/2026-12-04-close-pause-lifecycle.md`：暂停/关闭的定夺与落地记录；与 `SRV-12`/`SRV-18` 的历史一致。
- `docs/tmp/第五轮审计工作.md`：urgent 饥饿（HR1）、控制预算起点（P2）、Hello 与 accept 上界（`SRV-27`/`SRV-35`）、close 先删映射再转发的历史。
- `docs/tmp/2026-12-06-wait-convergence-yddr.md`：分区文档的格式与分类口径来源；本文件沿用其 A/B/C/D 与模板。
