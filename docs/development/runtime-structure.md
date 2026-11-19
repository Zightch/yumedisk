# 运行时结构约定

本文档定义仓库内异步循环、定时循环、后台 worker、队列消费、重试调度、清理等运行时结构的统一约定。它只约束结构，不重复具体业务策略，也不替代各子项目的接口与实现文档。

更新时间：2026-11-19

## 1. 文档目标

- 固定当前仓库允许使用的运行时结构形态。
- 防止“接口是单步、调用方默认批量”或“底层已批量、上层仍按单步心智书写”的结构漂移。
- 为后续新增异步/定时/后台机制提供统一规则和命名。

## 2. 适用范围

- 异步回调触发的处理循环。
- 定时器、轮询器、watchdog、reaper、reconciler。
- 队列、缓冲区、待办集、待删除集、待清理集的消费。
- 重试、重连、回收、关闭、退出和 drain 路径。

## 3. 运行时结构分类

### 3.1 单步推进

一次调度只推进一个元素，或推进一个最小动作，然后立即返回。

适用场景：

- 需要严格串行化。
- 需要显式声明公平性或背压要求。
- 外部动作代价高，不适合在一次调度内连续吞吐多个元素。

固定要求：

- 接口语义必须固定为“单元素”或“单动作”。
- 调用方如果要批量处理，必须显式在上层写循环，不能靠底层偷偷扩义。

### 3.2 批量处理

一次调度会持续处理当前可见积压，直到处理为空，或达到停止点后再返回。

适用场景：

- 该层职责本来就是“把当前积压处理干净”。
- 该层面对的是快照、待办集或一次性待清理列表。
- 批量处理比多次调度更直接。

固定要求：

- 必须在接口名或调用名上体现批量语义。
- 停止条件必须清楚，不能在没有说明的情况下做“处理一部分就停”的隐式半批量。

### 3.3 常驻 worker

线程、goroutine 或后台任务长期存活，在循环体内等待、唤醒、重试或推进工作。

适用场景：

- 持续串行消费队列。
- 持续做 heartbeat、retry、reconnect、watchdog。
- 需要自己持有等待条件和停止条件。

固定要求：

- 必须写明停止条件、退出路径和资源释放动作。
- 必须写明每一轮是“单步推进”还是“批量处理”，不能把两种语义混在一个循环体里靠分支临时决定。

## 4. 层次选择规则

- 同一层职责必须先选定一种主模型，不允许一半单步、一半隐式批量。
- 底层如果暴露 `poll`、`pop`、`take` 这类单步接口，上层要做批量时必须显式写循环，由上层拥有批量语义。
- 底层如果暴露 `drain`、`reap`、`sync` 这类批量接口，调用方不能再按单元素心智组织状态机。
- 如果同一类数据既要支持单步，又要支持批量，拆成两个名字和职责都分得开的入口，而不是复用同一个入口承载两套语义。
- 不允许同类职责在一个模块里写成单步，在另一个模块里写成底层隐式 drain，却没有文档说明。

## 5. 命名规则

- `poll_*`、`pop_*`、`take_*`：表示单元素或单快照提取，不默认批量。
- `drain_*`、`reap_*`、`sync_*`：表示处理完当前积压、当前集合或当前状态。
- `run_*`、`watch_*`、`worker_*`：表示常驻循环体、后台拥有者或长期任务。
- `tick_*`、`retry_*`、`reconnect_*`：表示按节拍或失败后重复推进的动作。
- 如果名字和行为不一致，优先改名，不靠注释硬撑。

## 6. 职责划分规则

- 队列所有者负责自身锁和一致性，不把外部 I/O、外部回调、阻塞等待长期放在共享锁内。
- 批量处理前如果需要在锁内读取状态，优先在锁内完成快照，然后释放锁，再执行外部处理。
- `close`、`stop`、`cancel` 必须能让等待中的 worker、watcher 或 drain 流程确定性退出，不能依赖额外的隐式事件。
- 定时循环只保证“按节拍再次尝试”，不保证每个 tick 处理固定数量，也不保证天然公平分片；如果需要这些性质，必须在结构上显式设计出来。
- 需要顺序、优先级、去重或幂等语义时，只允许一个决策点，不能分散在多个循环体里各自补一部分。

## 7. 禁止写法

- 底层接口名看起来是单步，实际内部偷偷把当前队列 drain 完。
- 底层接口名看起来是批量，实际只处理一个元素却不在名字或文档里说明。
- 定时回调内部既不是严格单步，也没有批量停止条件，而是根据调度碰运气处理若干个元素。
- 同一锁内既持有队列，又执行外部 I/O、外部通知或潜在重入回调。
- 后台 worker 没有 stop 路径，只能靠进程退出回收。
- 一个职责需要顺序保证，却同时由多个循环体共享推进权。

## 8. 当前仓库基线

当前仓库已经存在以下合法模式，这些模式本身不冲突，但各自职责必须保持清楚：

- `BackendRust` 的托管队列接口对外是单元素 `poll_*`，批量语义由调用方决定。`rust-cli` 的信令循环 `BackendContext::run_signal_loop` 每轮先把响应队列和会话通知队列里的当前积压收完，只有两条队列都空时才用 `AkWaitResponse` 阻塞等待响应队列的唤醒事件，不再用固定周期的 `Sleep` 轮询。`AkResponseQueuePush` 入队时 `SetEvent`、出队到空时 `ResetEvent`，所以从收完到进入等待之间到达的响应不会丢唤醒。
- AppKernel 的读 worker 是常驻 worker，每轮批量推进一次当前可见工作：完成一条 `READ_BATCH` 取回读事件、把收割到的读数据写进该批输出缓冲的载荷区，并在下一次投递里用 `READ_BATCH_ACK` 结算上一批读、同时投出下一批槽。结算和投槽在同一条命令里完成，应用不单独派发读 ack；启动预热阶段也使用 `READ_BATCH`，此时 `AckCount = 0`。`AkDiskDrainCompletedReadPlane` 通过 `out_drained` 报告本轮是否收割到完成；收割到就立即开始下一轮，只有确认没有新完成时才用 `WaitForMultipleObjects(..., AK_DISK_SLOT_ENGINE_POLL_MS)` 等待下一个完成事件。读数据要在它所属批的下一次投递之前写进缓冲，否则这笔读只能退回两笔往返（先单独确认再投批），每个读多付一次等待周期。读 worker 每个在途批只放一个事件句柄进等待；`AkDiskValidateParams` 在建盘前按 `MAXIMUM_WAIT_OBJECTS` 拒绝越界的 `queue_depth` 与 worker 数组合，不让它在运行期才以 `WAIT_FAILED` 暴露。
- AppKernel 的写 worker 是常驻 worker，每轮批量推进一次当前可见工作：投出可用写槽、收割已完成的写槽。`AkDiskDrainCompletedWritePlane` 通过 `out_drained` 报告本轮是否收割到完成；收割到就立即开始下一轮，只有确认没有新完成时才用 `WaitForMultipleObjects(..., AK_DISK_SLOT_ENGINE_POLL_MS)` 等待下一个完成事件。否则刚空出来的写槽要等到下一次完成事件到达才被重新投出，在途请求数会在每个等待周期里少一份，队列深度越高缺口越明显。写槽的持久化确认由 `WRITE_ACK_BATCH` 独立承担，写 worker 不派发 ack；`AkDiskDrainCompletedWritePlane` 的 `out_drained` 只在写 worker 处取值，写 ACK 回刷线程传 `NULL`。
- denseMem 直通是唯一允许 `YumeDiskSCSI` 直接读写介质的路径：App 创建盘时建立并锁定共享 section，SCSI 持有已锁定 MDL，在 `HwStartIo` 的提交者线程完成拷贝和 SRB。文件盘、稀疏盘和网络盘仍走 `AppKernel` 数据面；介质指针、租约和 staging 仍由 `AppKernel` 持有。
- `rust-cli` 和 `tauri-client` 的后台同步、reaper、event reconcile 更偏“单次唤醒后处理完当前积压”。
- YDDR 进程内只允许一个 incident coordinator，统一分配事故 ID 和固定 5 秒增强窗口；窗口内的产品、WinAPI、transport/session、cache 和 drop 触发只能加入已有主 ID。独立 `yumedisk-diagnostic-incident` worker 拥有 start/final/session-final snapshot 与 summary 写入权，普通命令和 final stop 各有有界通道，事故业务线程不执行 snapshot 回调。
- YDDR recorder 的事件落盘容量固定分为 normal、incident、finalization 三段：默认 512 MiB session 中为 incident 单独保留 16 MiB、为最终结束保留 2 MiB。只有 `incident_id != 0` 的事件和其栈字典进入独立 incident 通道并使用 incident reserve；普通 critical 仍属于 normal 区。incident reserve 只决定容量来源，分片保护只由 collector 尚未完成的 incident `post/final` 固定快照决定；快照完成后的迟到 incident 事件不得重新建立滑动窗口淘汰屏障。collector 顺序固定为 control、incident、critical、normal，incident reserve 耗尽只关闭事故区并写独立 marker，不能挤占 session-final/complete 所需的 finalization reserve。
- YDDR snapshot provider 只允许有界 `try_lock`、原子读取和数字转换，默认回调预算为 10ms；锁竞争、回调失败、超预算和事件拒绝分别进入 unavailable/failed/budget-exceeded/dropped 状态。provider registration 使用 RAII 注销，不得为了保留诊断对象而延长 Backend、network session 或 cache 生命周期。
- YDDR `ProcessObserver` 固定由一个常驻 sampler worker 拥有进程资源和模块目录采集权；每轮只读取有界系统快照，在资源达到变化阈值、heartbeat 或 final 收尾时入队，日志落盘仍由唯一 collector 负责。allocation 数据只通过无锁计数器协作采样，sampler 不暂停或遍历业务线程执行上下文。
- YDDR 对普通快速 wait/sync 和已证明正常的 readiness 链使用独立固定桶聚合；readiness 范围固定为 `recv/send` 成功或 WouldBlock、`WSAGetLastError` 的正常异步状态、Mio AFD poll 提交/预期取消及其 IOCP completion。其他 pending/completion/native status、异常错误、250ms 以上长尾、显式栈和事故窗口事件不得聚合。hook 只尝试取得桶 SRW lock，竞争失败进入同桶固定原子旁路计数，不退化成全量明细；每 1024 次保留样本，scanner 周期 flush，stop 在 hook 排空后 flush 残余并再次排空 writer。
- YDDR native pending table 同时保存系统调用使用的主键和 IOCP 返回的 completion key；`NtCancelIoFileEx` 通过主键标记取消意图，completion 通过任一键结束同一 operation。只有已关联的 Mio `IOCTL_AFD_POLL` 取消链可将 `STATUS_NOT_FOUND`、`STATUS_CANCELLED` 或 `ERROR_OPERATION_ABORTED` 标为预期结果，禁止全局忽略这些状态码。
- YDDR 对 `IOCTL_YUMEDISK_APP_COMMAND(0x222402)` 只在 DeviceIoControl hook 入口执行一次 SEH 保护的定长头读取；输入至少 48 字节时提取偏移 4 的命令号，并通过 pending table 传递到 wait/IOCP completion。事件只保存 `device_command` 数字和 present flag，不解析或复制后续 payload。
- YDDR WinAPI coverage 不能用默认排除掩盖新增系统入口：窗口、GDI、Shell、COM 和 WebView 装配模块按明确模块清单归为诊断范围外；当前产品不使用的 `CopyFileExW` 也明确归为文件设备域的诊断范围外。条件变量等待归为高频 wait/sync；其他未认识的签名和 ordinal 继续保留 `unknown`。Release 验收必须同时检查 unknown 与 failed，并可从 coverage 明细追溯模块和函数。
- YDDR WinAPI 调用栈只在 native observer 的故障、长尾和 incident 明细处理点统一采集；优先使用 `RtlCaptureStackBackTrace`，其返回空栈时必须在 SEH 保护内通过 x64 `RtlVirtualUnwind` 回退，且至少保留到调用模块的帧。业务层不得复制调用栈采集逻辑。
- YDDR provider 顺序固定为 incident、process、WinAPI，停止时反向先结束 WinAPI，再生成 process final sample，最后由 incident worker 写事故结束、session final snapshot 和 summary。sampler 与 incident worker 都必须由显式通知响应 stop；生命周期 deadline 到期时保留 worker 供下一次 stop 重试，不做无界 `join`，也不允许未清理 worker 与下一代 session 并存。
- `tauri-client` 只允许主实例在 Tauri Builder 启动前部署并加载内嵌的 `yddr-winapi.dll`，目标固定为 `~/.yumedisk/yddr-winapi.dll`；相同 SHA-256 必须直接复用，不同内容通过同目录临时文件原子替换。安装后的进程 manager 默认保持 `Stopped`，框架加载本身不得启动 provider、创建 session 或写诊断日志。
- `rust-cli` 退出时先停止 YDDR，再销毁 `CliHost` 持有的 Backend、network 和 cache；这样 final snapshot 在 provider registration 与业务对象仍存活时完成。诊断停止不得持有 `CliHost` 业务互斥锁。
- `rust-cli` 和 `tauri-client` 共享的 `network_core` transport 由单个常驻 I/O owner 独占 socket 与 TLS 状态；业务连接阶段固定使用非阻塞 socket，由 `mio` readiness 同时推进读写，发送入队通过 `Waker` 唤醒 poll，不允许先清空发送队列再读 socket。
- `network_core` 的 TLS 业务热路径固定使用显式 I/O pump：可读时依次推进 `read_tls`、TLS record 处理和明文 frame 解码，可写时依次推进明文写入与 `write_tls` 密文排空；不使用会把 socket 等待隐藏在业务读写调用内的 TLS stream 包装。
- `network_core` 的 physical writer 每次只持有一个完整 frame，按 heartbeat、urgent、normal 选择下一帧；当前 frame 的明文与对应 TLS 密文未全部送入 socket 前不可切换。`close` 同时关闭队列、唤醒 poll 并 shutdown socket，使常驻 owner 确定退出。
- `network_core::NetworkRuntime` 是 client endpoint、connection generation、logical session 与 wire binding 矩阵的唯一 owner。同 endpoint 的 acquire 由一个推进者串行建立连接，不同 endpoint 可并行；active acquire 使用 RAII 租约阻止 idle release。应用 shutdown 后，迟到连接、binding 和 notice 回调不得重建矩阵。
- `SessionCloseNotice(RouteLost)` 是 logical session binding 丢失事件，只允许暂停命中的 session，并在当前在线 connection 上重新执行 auth/open/renegotiate/resume/describe；不得关闭或换代同 endpoint 的物理 connection。恢复期间发生 transport 故障时才提升为一次 endpoint 重连，由同一个 coordinator 在新 generation 上恢复全部仍存活的 Auto session。
- session 恢复请求必须与 coordinator 条件变量使用同一 runtime 互斥锁发布，worker 退出标志必须在 session 注册使用的同一锁序中清除，避免丢唤醒和“已注册但无 worker”。关闭、terminal、旧 generation 或 metadata 不一致的结果只结束对应 logical session，不能复活已注销对象。
- gateway 在 route 暂不可用时可能于 `AuthStart` 或 `AuthFinish` 返回 `ErrAuthFailed`；两个认证阶段必须统一映射为 session 恢复可重试的 `UnauthorizedDisk`。不能把 AuthStart 的同一状态遗留为通用协议错误，否则 storer 短暂离线会错误终止 logical session。
- client 主动关闭 logical session 时，`SessionCloseNotice` 进入 urgent 队列，并只在同一个 1 秒总截止时间内等待当前完整控制帧交给 socket；该确认只属于 close 路径，不能进入普通控制或数据热路径，也不能打断已经开始发送的 frame。
- `tauri-client` 网络恢复固定为“短锁收集无效盘 + recovery intent 去重 + endpoint 分组 lease + 独立 worker”。在线或 Auto 恢复中的 logical session 直接复用；无效盘才提交恢复意图，worker 按 endpoint 持有 active acquire lease 后逐个执行 Auto auth/open/renegotiate/resume/describe。连接级临时失败保留待恢复意图，不可恢复的 session 故障只影响对应盘；删除、shutdown 后的迟到结果不得重新插入或复活 session。
- `server` 中的 writer、heartbeat、reconnect 更偏“常驻 worker + 每轮推进一个最小动作”。
- `server/internal/frame` 只做帧定界：`ReadFrameInto` 读 2 字节长度和 payload，`WriteFrame` 写长度和 payload；不 import `proto`、`session` 或存储。
- `server/internal/sessionio.Runtime` 是连接级会话运行时。`read_loop.go` 的读循环只做 `frame.ReadFrameInto` -> `frameclass.ClassifyFrame` -> 投递到 heartbeat、lifecycle 或 data lane -> 下一轮读；投递只入队并返回。`runtime.go` 持有连接、writer 和生命周期状态，`heartbeat_lane.go` 与 `lifecycle_lane.go` 各自消费控制帧。
- `server/internal/sessionio/frameclass.ClassifyFrame` 是业务连接的唯一 frame 分类入口；`ClientFacingProfile`、`StorerLinkProfile` 和 `GatewayStorerProfile` 只声明连接方向差异，统一完成 header、flags、opcode、request/session 标识和 request body 校验，并把已解析的 `Frame` 交给 lane。
- client connection、storer link 和 gateway-storer reader 共用 `frame.ReadFrameInto`、`sessionio/frameclass.ClassifyFrame`、`sessionio/writer.PriorityWriter` 和统一协议错误处理；client/whole 通过现有 Gateway client runtime 装配，gateway-storer 保留 pending response 与 notice queue 的业务职责。
- `server/internal/sessionio/writer.PriorityWriter` 是常驻单步 physical writer；每轮只取一个完整 payload，交给 `frame.WriteFrame` 写入 socket。normal、urgent、heartbeat 三个队列容量分别为 64、16、4；urgent 连续发送 8 帧后让出一帧 normal。
- `server/internal/sessionio/capacity.Estimator` 由 runtime 持有，按连接采样带宽；sessionio 不把带宽状态复制到 transport。
- pause 状态有两个持有者，职责不同：`server/internal/session.Record.Paused` 是逻辑 session 的生命周期状态，由 session manager 的 `SetPaused` 写入，数据请求准入在这里拒绝；`sessionio/writer.PriorityWriter.pausedSessions` 是单条连接上的输出闸，只暂停该 session 已排队的 normal 帧，其他 session 继续发送。`Runtime.SetSessionPaused` 只把后者转发给 writer。
- server 的 data admission 是有界队列语义：`read_loop.go` 先占用 `dataPipelineCapacity = 64` 的准入槽，再把 data 帧交给 `data_scheduler.go`；scheduler 固定启动 `dataWorkerCapacity = 8` 个 data worker。读之间可以并行；同一 session 的写保持单飞，并且要等该 session 已准入的读排空。队列满时读循环阻塞在准入槽上，不隐式 drain，也不允许无限扩容 payload 内存。
- data scheduler 的停止条件固定为：每轮先调用 `dispatchDataTask` 直到没有可运行任务；没有任务时阻塞在 `done`、idle 请求、新 data 帧和 completion 四个来源上。`r.done` 关闭后 scheduler 返回；data worker 在 `r.done` 关闭或 handler 返回 `context.Canceled` / `context.DeadlineExceeded` 时退出。
- close barrier 由 `close_barrier.go` 持有：读循环收到 `SessionCloseNotice` 后先登记该 session 的 barrier，data worker 在调用 handler 前等待 barrier；lifecycle lane 处理完 close 帧后关闭 barrier。close 前已准入的响应在 `sessionClosed` 之后不再写回连接。
- `windows/network-core/src/disk_session/data_plane.rs` 的 `CHUNK_PIPELINE_DEPTH = 8` 控制大请求分片流水：一笔大于 `MAX_DATA_PLANE_RAW_BYTES` 的读写先按帧上限切成互不重叠的分片；分片数不超过 1 时串行执行，超过 1 时开 `min(8, 分片数)` 个线程从共享队列取分片并发执行。任一分片失败只记录第一条错误，其他线程不再取新分片，已经在途的分片各自结算；调用方拿到首个错误。空请求直接成功，偏移加法溢出按 `InvalidArgument` 返回。
- 异步 notice worker 只在锁外执行跨连接通知；notice 的非阻塞输出准入在预算耗尽时结束目标 connection，不能把外部 physical write 等待带回 reader。close 决策进入 urgent 队列前，唯一 writer owner 会淘汰尚未开始发送的同 session stale data-changed；当前 frame 仍不可中断。

后续如果新增与这些不同的新结构形态，必须先更新本文档，再写实现。

## 9. 变更要求

- 只要新增或修改了异步循环、定时循环、后台 worker、队列消费语义、退出语义，就要同步检查本文档是否仍然成立。
- 如果代码行为已经改变，而本文档还保留旧语义，视为文档错误，必须立即修正。
- `docs/tmp/` 可以讨论候选方案，但定稿后以本文档的当前约定为准。

## 10. 开发自检清单

- 这个运行时职责的主模型是否只有一个？
- 接口名是否直接反映单步或批量语义？
- 是否存在底层单步、上层默认批量但没有显式循环的漂移？
- 是否把外部 I/O、外部回调或潜在阻塞动作放进了共享锁内？
- `close`、`stop`、`cancel` 是否能让该路径确定性退出？
- 如果顺序、优先级、去重、幂等有要求，决策点是否只有一个？
