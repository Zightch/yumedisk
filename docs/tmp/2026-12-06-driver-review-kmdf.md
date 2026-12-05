# YumeDiskKMDF 深度审查（A/B/C/D 四类）

## 范围与方法

- 审查对象：`windows/YumeDiskKMDF/**` 的全部源码（`driver/`、`device/`、`session/`、`transport/`、`control/`、`core/`）。
- 未读 AppKernel、未读 YumeDiskSCSI、未读任何描述上层需求的文档。
- 唯一越界读取：`windows/shared/yumedisk_proto.h`，仅用于确认本驱动调用的 miniport 端点契约（SubmitRoutine / 完成例程 / 超时字段）。它定义的是本驱动的对端协议，不是上层需求。
- 判据：只处理已证实会发生、且自己有权决定结果的事；不为上游可能违约而加锁/超时/补发/去重；下游可能出错，上游必须承受并给出确定结果。跨不可控边界的等待是合法例外；边界只覆盖边界本身。

## 1. 结论摘要

| 类别 | 条数 | 说明 |
|---|---|---|
| A 下游猜上游 | 6 | 关闭清扫 BUSY 重发、关闭入口超时提前返回、超时 abandon 机制、回调去重（token + 3-认领）、活动链表去重标志、与框架重复的独占计数 |
| B 反向违反 | 6 | release 关闭链没有任何失败结果、丢弃 IoCallDriver 返回值、丢弃 detach 失败、同步命令契约只写在自家头文件、friendly-name 注册失败被吞、注销回调静默假设（待核实） |
| C 无主等待 | 3 | release 故障处理用无主事件永久等待、watchdog 回调充当关闭执行者、watchdog 关闭后设备归属无人回收 |
| D 合法例外 | 5 | 心跳看门狗、StorPort 完成等待、SRB 超时字段、PnP/对象管理器边界、app 面输入校验 |

总体判断：该驱动在**“不为自己不确定的事加超时”**这一点上大体是清醒的（release 全部无限等待、大量注释解释为什么不等），但它把“不给超时”执行成了**“不给结果”**：一旦自己调用链上的 miniport 违约，关闭线程就永久停住（B1/C1/C2）。同时保留了两处真正的“猜上游”机制：关闭清扫的 BUSY 无限重发（A1），以及 slot 回调的 token/完成认领去重（A4）。另有若干“双保险”式状态（A5/A6）应当删掉。

---

## 2. A 类明细（下游猜上游）

### A1 关闭清扫对 STATUS_DEVICE_BUSY 的无限重发

1. **位置**：`session/session.c :: ControlSendSessionCleanup`（由 `ControlSessionCloseOwner` 调用）。
2. **代码形态**：轮询重试循环。收到 `STATUS_DEVICE_BUSY` 后 `KeDelayExecutionThread(10ms)` 再重发 `RemoveAllDisks`；release 的预算是 `CTRL_WAIT_INFINITE_MS`，即永久重发；每次重发都重新构造一条同步 IRP 并以无限等待收尾。
3. **假设的上游**：YumeDiskSCSI 的 target 生命周期栅栏（建盘/单盘移除占用）。这个假设在代码里只有一句注释（“另一个生命周期入口卡住了”），没有协议文字保证“栅栏一定在有限时间内释放”。更关键的是：栅栏可能被**同一会话仍在途的** Create/RemoveDisk 持有，而关闭路径把清扫放在排空在途请求（`ControlSessionDrainInFlightIo`）**之前**发送，于是它在等一个自己本可以先排空的自家请求。
4. **上游违约后果**：关闭线程每 10ms 发一条控制命令，永不返回；`EvtFileCleanup` 不返回，文件句柄关不掉，设备不可再打开；没有故障记录（BUSY 在 release 不算超时）。
5. **正确归属**：BUSY 不是“稍后再试”的信号，而是 SCSI 生命周期调度的结果。应由 SCSI 侧把清扫排进同一栅栏的队列（或让清扫返回确定结果），KMDF 把 BUSY 当确定错误；同时关闭顺序应为“先排空在途请求，再发清扫”，消除自等待。
6. **严重度：高** —— 全驱动唯一一处 release 下的无界重发，且重发对象可能是本会话自己的在途命令。

### A2 后到关闭入口的“预算用完就返回”

1. **位置**：`session/session.c :: ControlSessionClose`（`#if DBG` 分支）。
2. **代码形态**：`KeWaitForSingleObject(&CloseDoneEvent, ..., 5s)`，超时后直接 `return`，注释写明“等待使用自己的关闭预算，超时后直接返回”。
3. **假设的上游**：关闭 owner 会在 5s 内结束。但 owner 在 DBG 下的阶段预算合计可达 5s（cleanup）+1s+1s+1s+1s，没有任何机制保证它在 5s 内完成；`TestCloseTimeoutMs` 注入还能把 cleanup 一段拉到 5s。
4. **违约后果**：`EvtFileCleanup` 作为后到者先返回 → WDF 删除 file object（连同 `SessionLock`、watchdog timer、file context）→ owner 继续读取已释放的 `CTRL_FILE_CONTEXT`，释放后使用。release 分支无限等待，反而是正确的一侧。
5. **正确归属**：删除这个超时返回。后到者只应等 owner 的确定完成；owner 的故障路径自己 bugcheck，使后到者不可能“活着返回”。
6. **严重度：中** —— 只在 DBG + 慢关闭时触发，但后果是 UAF，且是判据中明确点名的“超时后按失败完成”分支。

### A3 超时后 abandon / 有界泄漏的二套语义

1. **位置**：
   - `transport/miniport/miniport.c :: ControlSendMiniportBuffer`（`STATUS_TIMEOUT` 时不释放 `ioctlBuffer` / `statusBlock`）
   - `transport/miniport/miniport.c :: ControlSendSessionCleanupBounded`（超时不释放 `message`）
   - `transport/miniport/miniport.c :: ControlDetachMiniportEndpoint`
   - `transport/runtime.c :: ControlTransportRuntimeAbandonSyncCommandBuffer`
   - `transport/miniport/miniport.c :: ControlProxyCommand`（超时时走 abandon）
2. **代码形态**：有限超时 + “超时后放手、对象有界泄漏、把 STATUS_TIMEOUT 交给调用方再决定”的分支。release 里所有正常路径传的都是 `CTRL_WAIT_INFINITE_MS`，唯一有限的是 DBG 的 detach 窗口和 debug 注入的 cleanup 预算，所以这套语义只在 DBG 可达。
3. **假设的上游**：port driver / miniport IOCTL 可能不完成，因此必须能在等待超时后“安全地不回收”。
4. **违约后果**：DBG 下泄漏一次缓冲区并返回 `STATUS_TIMEOUT`，调用方记录快照并 bugcheck；release 不可达。问题不在于泄漏量，而在于关闭路径因此有了“超时返回”这条第二语义——所有调用点都必须记住“这个 status 意味着对象已经放弃”。这正是判据要删的形态。
5. **正确归属**：若保留 debug 检测窗口，超时就应直接记录快照并 bugcheck，不要构造一条“返回失败、对象泄漏、调用方再处理”的路径；或者彻底删除超时，与 release 的无限等待同构（“不做活性判断”已经写在注释里）。
6. **严重度：中（仅调试可达）** —— 它把“检测器”和“失败语义”混在一起。

### A4 完成回调的 token 认领与三态完成标志

1. **位置**：`transport/slot/slot.c :: ControlCompleteDirectSlot`、`ControlTryClaimAsyncSlotCompletion`、`ControlSubmitSlotMessage`；`transport/runtime.h` 的 `CompletionState` / `ActiveToken`。
2. **代码形态**：`ActiveToken` 的 CAS 认领（注释：“重复或迟到的回调找不到可认领的东西”）；以及把 0/2/1 三个状态都 CAS 成 3 的“唯一完成所有者”去重标志。
3. **假设的上游**：miniport 的完成回调可能重复、可能迟到、可能与 submit 返回的顺序不符。但共享协议写的是“**恰好一次**”：SubmitRoutine 返回 STATUS_PENDING 时保留 token 并必定回调一次，否则内联完成且不回调。0→1 / 0→2 两种交接是契约内合法的两种时序（延后完成 / 内联完成），必须保留；token 认领和 3-认领是契约外的去重。
4. **违约后果**：若 miniport 违约，这两层把“重复/迟到回调”静默吞掉——缺陷被掩盖，不留下任何证据；若契约成立，两层完全冗余，却给每个 slot 对象增加了一个跨线程状态机的推理负担（`CompletionState` 的四个取值需要读者同时理解“谁在 submit 内、谁在回调里”）。
5. **正确归属**：miniport 自己按 token 记账并保证恰好一次（这是它可执行的不变量）；KMDF 删除 token 认领与 3-认领，保留 0/1/2 交接。若要留证，在 DBG 里断言“同一 token 的第二次回调 / 未认领的迟到回调”并 bugcheck，而不是静默返回。
6. **严重度：中** —— 判据点名的“去重标志”，代价是把上游违约变成静默行为。

### A5 活动链表 + ActiveListed 去重标志

1. **位置**：`transport/runtime.c :: ControlTransportRuntimeAcquireSlotRequest` / `ControlTransportRuntimeReleaseSlotRequest`；`transport/runtime.h` 的 `ActiveList` / `ActiveListed`；`ActiveListLock`。
2. **代码形态**：自旋锁保护的链表插入/移除 + 一个标志位，理由是“关闭路径可能先把节点移走，正常释放方不能再移一次”。
3. **假设的上游**：同一个 slot 请求可能被两个线程释放。但当前代码的释放 owner 只有一个（`CompletionState` 的认领已经保证唯一），而且注释里提到的“abandon 路径”在代码中**根本不存在**：`ActiveList` 只被插入和移除，从未被任何遍历使用。
4. **违约后果**：不产生等待；纯粹是多余的锁和状态。真正的风险是注释误导后来者去实现那条 abandon 路径，从而引入真的双移除/双插入。
5. **正确归属**：删除 `ActiveList`、`ActiveListed`、`ActiveListLock` 及相关注释；回池只需“唯一 owner 调一次 `ReleaseSlotRequest`”。
6. **严重度：低** —— 死代码式双保险。

### A6 与框架重复的独占打开计数

1. **位置**：`session/session.c :: ControlSessionTryOpen` / `ControlSessionReleaseDeviceOpen` / `ControlSessionInitialize`；`device/device.c :: ControlAddDevice`；`core/defs.h` 的 `OpenLock` / `OpenCount` / `OpenFileObject`。
2. **代码形态**：自旋锁保护的 `OpenCount != 0` 检查，返回 `STATUS_SHARING_VIOLATION`；释放时再按 `FileObject` 比对。
3. **假设的上游**：框架可能允许第二个文件对象同时打开，因此需要自己再判一次。但 `ControlAddDevice` 已经调用 `WdfDeviceInitSetExclusive(DeviceInit, TRUE)`，框架保证同一时刻只有一个打开。
4. **违约后果**：无。只是同一保证的两份实现，两者一旦分叉（例如某条失败路径忘了释放 `OpenCount`）就会制造框架不会制造的假 SHARING_VIOLATION。
5. **正确归属**：删除驱动自己的独占计数与锁，依赖 `WdfDeviceInitSetExclusive`；若确实需要“当前是哪个 file object”，框架的唯一性已经保证一个指针就够。
6. **严重度：低** —— 与框架契约重复的双保险。

### 已核对、不计入 A 的相关机制

- **跨进程输入校验**：TargetId / SlotType / 长度 / 偏移检查，以及 `ControlTryReservePendingEventSlot` 对“同一 target 已有 event slot”返回 `STATUS_DEVICE_BUSY`。它们返回确定错误、不等待，属于跨进程边界校验（D5），不是在猜上游不返回。
- **runtime 的“取 active 引用后重查 State”**（`AcquireSlotRequest` / `AcquireSyncCommandBuffer`）：这是内部无锁引用计数的正确做法，不是猜上游。
- **计数排空**（`InFlightRequestCount` / `PendingSlotCount` / runtime `ActiveCount`）在 release 的无限等待：与判据一致（不猜上游违约）。它的问题在 **B1**（没有失败出口），不在 A 本身。
- **心跳与 watchdog**：跨进程活性协议，见 D1。
- **媒体从不被 KMDF 直接等待**：读写在直连端点异步完成，没有为远端介质设置超时；媒体契约在 miniport 侧。

---

## 3. B 类明细（上游没有承受下游的失败）

### B1 release 关闭链没有任何失败结果

1. **位置**：`session/session.c :: ControlSessionDrainCounter` / `ControlSessionCloseOwner`；`transport/runtime.c :: ControlTransportRuntimeDrainActive` / `ControlTransportRuntimeStop`；`transport/miniport/miniport.c :: ControlCloseMiniportHandle`；`session/close/fault.c :: ControlCloseFaultRecord`（release 分支）。
2. **代码形态**：release 下每个关闭阶段都是无限等待；唯一被当作“故障出口”的 `ControlCloseFaultRecord` 在 release 里对**栈上新建的、永不 signal 的** `KEVENT` 做无限等待。
3. **假设的下游**：miniport（本驱动直接调用、可控）一定完成它保留的每个 token；port driver 一定完成每条 IRP。
4. **违约后果**：不产生任何确定结果——关闭线程永久阻塞，`EvtFileCleanup` 不返回，file object 不删除，句柄关闭不返回；没有 bugcheck、没有 dump（除非系统开了 hung 检测）。
5. **正确归属**：下游可能出错，上游必须承受并给出结果。既然 miniport 是自己代码，应把“每个 token 恰好一次完成”做成 miniport 侧可执行的不变量；KMDF 关闭路径必须给出确定结局（失败返回并保持会话不可用，或所有构建都 bugcheck）。把“文档化的硬挂”当结局，不满足“必须给出确定结果”。
6. **严重度：高** —— 关闭路径的每一个等待都只对下游永不违约这一种情况成立。

### B2 丢弃 IoCallDriver 的返回值

1. **位置**：`transport/miniport/miniport.c :: ControlSendSessionCleanupBounded`。
2. **代码形态**：`(VOID)IoCallDriver(...)` 之后直接在 `DoneEvent` 上无限等待。
3. **假设的下游**：StorPort / 端口驱动一定完成这条 IRP 并 signal 事件。
4. **违约后果**：若下层返回一个同步错误却没有完成 IRP（或 IRP 被静默丢弃），事件永不 signal，关闭永久等待，且这块 `message` 内存没有任何一方知道该不该回收。
5. **正确归属**：这是不可控边界，等待本身合法（D2）；但调用方必须读 `IoCallDriver` 的返回值（非 PENDING 的返回意味着 IRP 已结束或未入队），据此给出确定结果。边界例外只覆盖“等待”，不覆盖“丢弃下层的失败信号”。
6. **严重度：中** —— 边界上的等待合法，但失败信号被扔掉是“把下游一定正确当前提”。

### B3 detach 的非超时失败被静默丢弃

1. **位置**：`transport/miniport/miniport.c :: ControlDetachMiniportEndpoint` + `ControlCloseMiniportHandle`。
2. **代码形态**：只有 `STATUS_TIMEOUT` 被处理（进入故障记录）；其它任何失败都被忽略，同时把 `ControlSubmitRoutine` / `ControlMiniportContext` 清零并关闭 miniport 句柄。
3. **假设的下游**：detach 要么成功，要么超时。
4. **违约后果**：miniport 仍持有会话端点（其中的回调地址仍指向本驱动），KMDF 已关闭句柄并忘掉端点；下一次 Attach 才以 BUSY 暴露，而“哪个会话、什么状态、为什么 detach 失败”的现场已经丢了。
5. **正确归属**：detach 的结果属于关闭契约，失败必须作为确定结果上报或至少记录快照，不能静默清零。
6. **严重度：中低** —— 会延迟到下一次打开才暴露，且丢失诊断信息。

### B4 同步命令“一定内联完成”的契约只写在自家头文件

1. **位置**：`transport/miniport/miniport.c :: ControlSubmitSyncMessage`（当前无调用者）；`transport/miniport/miniport.h` 的注释。
2. **代码形态**：把调用方的 `Message` 指针当 `CompletionContext` 传给 submit 例程；若返回 `STATUS_PENDING`，只返回 `STATUS_DEVICE_PROTOCOL_ERROR`，不回收 token、不登记完成上下文。
3. **假设的下游**：同步命令永远不会被 miniport 延后。共享协议 `yumedisk_proto.h` 只写了 slot 命令的 PENDING 语义，没有“sync 命令必定内联完成、CompletionContext 永不回调”这一条。
4. **违约后果**：miniport 若延后，会在 `Message` 已被调用方复用/释放之后回调 `ControlCompleteDirectSlot`，后者把任意缓冲区当成 `CTRL_ASYNC_SLOT_REQUEST` 去 CAS → 内存破坏。
5. **正确归属**：删除这条死路径；或把上述契约写进共享协议，并给同步命令一个不可回调的完成上下文 / 真正的同步完成例程。
6. **严重度：低（当前死代码）** —— 一旦有人按头文件注释启用它，就是高危。

### B5 friendly-name 注册失败被吞

1. **位置**：`device/device.c :: ControlAddDevice`（`(void)ControlFriendlyNameRegister(...)`）。
2. **代码形态**：忽略返回值。
3. **假设的下游**：PnP 通知注册不会失败，或失败无所谓。
4. **违约后果**：friendly name 永远不生效，没有任何状态位或日志让上层知道这项能力已失效。
5. **正确归属**：要么让 AddDevice 失败（能力缺失是确定结果），要么记录并暴露“friendly name 不可用”。
6. **严重度：低** —— 不影响 I/O，但属于静默丢失结果。

### B6 注销 PnP 通知后回调是否已退出（待核实）

1. **位置**：`device/friendly_name.c :: ControlFriendlyNameUnregister`。
2. **代码形态**：`IoUnregisterPlugPlayNotification` 返回后立即离开；回调 `ControlFriendlyNameApplyInterface` 使用 `Context`（device context）。
3. **假设的下游**：注销返回时回调已不在运行。
4. **违约后果**：若回调仍在运行，device cleanup 返回后 device object / context 被删除 → 回调访问已释放内存。
5. **正确归属**：按 WDK 语义，若 `IoUnregisterPlugPlayNotification` 不同步等待正在执行的回调，应改用同步版本（`IoUnregisterPlugPlayNotificationEx`）或自己等待回调退出。（本次未能在线核实该 API 的精确语义，标注为待核实。）
6. **严重度：低（待核实）** —— 是 PnP 边界的常见坑，不在本驱动的可控范围内，但契约必须写清楚。

---

## 4. C 类明细（无主等待）

### C1 release 故障处理用无主事件永久等待

1. **位置**：`session/close/fault.c :: ControlCloseFaultRecord`（`#else` 分支）。
2. **代码形态**：`KeInitializeEvent(&neverSignalled, NotificationEvent, FALSE)`，然后 `KeWaitForSingleObject(..., NULL)`。
3. **假设的上游**：无——它就是一个“没有人会推进”的等待。
4. **违约后果**：调用线程永久阻塞（按设计）。由于 release 的各个排空都是无限等待且不会返回 FALSE，这条分支实际上不可达；一旦因为计数逻辑本身出错而可达，就是一个只能靠 hung 检测才能看见的挂起。
5. **正确归属**：“停止世界”应当用所有构建都执行的 `KeBugCheckEx`，或给关闭一个明确的错误返回；用无主等待惩罚 bug 会把可诊断的缺陷变成无声挂起，而判据要求的是“把上游的契约写清楚并让它成立”，不是“让线程停住”。
6. **严重度：中** —— release 不可达，但可达时的行为是无主等待。

### C2 watchdog 回调本身是关闭执行者

1. **位置**：`session/session.c :: ControlEvtSessionWatchdogTimer` → `ControlSessionClose`。
2. **代码形态**：timer 回调作为关闭 owner 执行整条关闭链（清扫、排空、runtime stop、detach），链上每一段都可能无限等待（见 A1/B1）。
3. **假设的上游**：关闭链一定前进。
4. **违约后果**：timer 回调永不返回；按 WDF 的对象引用语义，timer / file object 无法删除，app 的句柄关闭也拿不到结果。没有任何一方被指定为“让这个回调前进”——它自己就是被指定的推进者，而它依赖的对象不在本驱动控制内。
5. **正确归属**：watchdog 只应“发起关闭并置状态”，不应成为关闭的执行者；关闭执行权应交给一个生命周期明确、失败可返回的路径（例如文件清理线程或专门的关闭工作项，由框架的生命周期兜底）。
6. **严重度：中** —— 与 B1 同源，但这里是“谁负责推进”的归属问题。

### C3 watchdog 关闭后设备归属无人回收

1. **位置**：`session/session.c :: ControlEvtSessionWatchdogTimer` / `ControlSessionCloseOwner` 与 `ControlSessionCleanup` / `ControlSessionReleaseDeviceOpen`；`device/device.c` 的 `WdfDeviceInitSetExclusive`。
2. **代码形态**：watchdog 关闭会话后，device-open 归属（`OpenCount` / `OpenFileObject`，以及框架的独占）仍由 app 的 file object 持有；只有 `EvtFileCleanup` 会释放它。
3. **假设的上游**：被判“心跳死亡”的 app 会自己关闭句柄。
4. **违约后果**：app 进程活着但心跳线程死了/主循环挂了 → 会话已是 Closed，但设备永远不可再打开（`STATUS_SHARING_VIOLATION`），直到该进程退出。watchdog 的回收没有落到设备这一层。
5. **正确归属**：要么在契约里明确“watchdog 只回收会话、设备回收交给进程生命周期”，要么给设备一条可重开的路径（允许新打开在旧 file object 仍存在时接管，或让 watchdog 把该 file object 标记为不可用并释放归属；后者受框架独占限制，属于设计变更）。
6. **严重度：中** —— 活性机制存在，但回收缺口正好落在“被判死的上游”身上。

> 交叉引用：A1 的 BUSY 重试同样是无主推进——它的推进方是另一个生命周期入口，本驱动没有任何一方被指定让栅栏释放。为避免重复计数，它只在 A 类统计一次。

---

## 5. D 类明细（合法例外，简短）

1. **心跳看门狗**（`session/session.c`，10s，心跳重启）：边界是 app ↔ 驱动的跨进程协议，另一端不可控，看门狗是活性协议本身。合法。
2. **所有 miniport / StorPort I/O 完成等待**（`ZwDeviceIoControlFile` + 事件、`ZwWaitForSingleObject`、清扫 IRP 的 `DoneEvent`）：另一端是端口驱动/I/O 管理器，不可控；release 不给自己加超时，方向正确。合法。
3. **`srbIoControl->Timeout = 3600s`**（`ControlSendPreparedMiniportBuffer` / `ControlSendSessionCleanupBounded`）：这是交给端口驱动的 SRB 超时字段，是平台侧兜底，不是本驱动的活性判断。合法。
4. **PnP / 对象管理器边界**（`IoGetDeviceInterfaces`、对控制设备的 `ZwCreateFile`、媒体 section 的 `ObReferenceObjectByHandle` / `ZwQueryObject`、friendly-name 的接口到达通知）：没有给通知加定时器，改用显式状态（`Active` 标志 + 失败时 `CancelTarget` / 清理时 `CancelAll`）吸收“通知可能不来”。这是本驱动里少见的“不猜上游”的正面例子。合法。
5. **app 面输入校验**（payload 边界、TargetId、slot 类型、每 target 一个 outstanding `PostEventSlot`）：跨进程边界，返回确定错误而非等待。合法，但需要写进 app 面契约（见行动清单）。

---

## 6. 行动清单

### 删

1. **A5**：`ActiveList` / `ActiveListed` / `ActiveListLock` 及相关注释。回池只保留“唯一 owner 调一次 `ReleaseSlotRequest`”。
2. **A4**：`ControlCompleteDirectSlot` 的 `ActiveToken` 认领与 `ControlTryClaimAsyncSlotCompletion` 的 3-认领；保留 0/1/2 交接。若要留证，改为 DBG 断言 + bugcheck。
3. **A6**：`OpenLock` / `OpenCount` / `OpenFileObject` 及 `SHARING_VIOLATION` 分支，依赖 `WdfDeviceInitSetExclusive`。
4. **A2**：`ControlSessionClose` 的 DBG 超时返回。后到者只等确定完成。
5. **A3**：超时 abandon / 有界泄漏分支；若保留检测窗口，超时直接记录快照并 bugcheck，不要返回 `STATUS_TIMEOUT` 再让调用方处理。
6. **B4**：`ControlSubmitSyncMessage`（当前无调用者）；若将来要用，先补契约。

### 改

1. **A1**：关闭清扫不再对 BUSY 重发。顺序改为“先在途排空 → 再发清扫”，并让 SCSI 侧把清扫排进生命周期栅栏（返回确定结果，不返回 BUSY）。
2. **B1**：给关闭路径一个确定结局（失败返回且会话保持不可用，或所有构建都 bugcheck），不要用无主等待当结局。
3. **B2**：检查 `IoCallDriver` 的返回值；非 PENDING 时按 IRP 已完成处理。
4. **B3**：detach 的非超时失败必须记录/上报，不得静默清零端点字段。
5. **B5**：`ControlFriendlyNameRegister` 的失败要么让 AddDevice 失败，要么记录并暴露能力缺失。
6. **B6**：核实 `IoUnregisterPlugPlayNotification` 的回调同步语义；若不同步则改用 `IoUnregisterPlugPlayNotificationEx`。

### 补契约

1. **B4**：在共享协议里写明“sync 命令必定内联完成、`CompletionContext` 永不回调”，或删除该命令路径。
2. **D5**：在 app 面协议里写明“每个 target 同一时刻只允许一个 outstanding `PostEventSlot`，第二个返回 `STATUS_DEVICE_BUSY`”。
3. **C3**：写明 watchdog 的回收边界（只回收会话，不回收设备打开归属；设备重新可用依赖进程/句柄生命周期）。
4. **A1**：在 SCSI / 共享协议里写明“清扫命令在生命周期栅栏下排队，绝不返回 BUSY”。
5. **C1/C2**：写明关闭链失败时的确定行为（哪一方给结果、返回什么、是否 bugcheck），并让 watchdog 只发起、不执行。
