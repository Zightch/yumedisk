# SCSI 建删盘作业槽设计（2026-12-06）

> **状态**：设计记录，实现已完成（2026-12-06）。本文保留当时的判断过程；当前生效的
> 契约以 [`lifecycle-guarantees.md`](../../projects/driver/lifecycle-guarantees.md) 为准，
> 两者的差异只会在本文的"待定"一节标注。

替换 `LifecycleBusy` 栅栏。已定：**每 adapter 一个 PASSIVE worker，串行执行**；PnP 移除不排队，立即返回 `SRB_STATUS_BUSY` 由端口驱动重试（见 §6）。

## 1. 为什么换

现在每个 target 一个 `volatile LONG LifecycleBusy`，CAS 抢、显式放。问题不在"用了原子量"，而在**等待的对象**：

- 抢不到的人等的是"另一个调用方释放"，谁都不知道对方什么时候放；
- 于是只能返回 `STATUS_DEVICE_BUSY`，把重试甩给上层；
- 建盘把 `MmMapViewInSystemSpace` 圈在栅栏里，栅栏持有时间 = 映射时间；
- 系统发来的移除拿不到栅栏就**静默丢弃**（`adapter.c` 的 `StorRemoveDevice` 分支）。

作业槽换的是：提交方等的是**自己那个作业的完成事件**，由执行体必然置位。等待方和被等待方不再互相依赖。

## 2. 状态

每个 target 一个状态，是 `Present` / `Configured` / `Removing` 的唯一来源：

```c
typedef enum _YUME_TARGET_STATE {
    YumeTargetEmpty = 0,   /* 没有盘，没有作业 */
    YumeTargetCreating,    /* 建盘作业执行中 */
    YumeTargetReady,       /* 盘可用 */
    YumeTargetRemoving,    /* 拆盘作业执行中 */
    YumeTargetAbandoned,   /* 适配器停止/意外移除，等待清空 */
} YUME_TARGET_STATE;
```

- `Present` 由 `Ready` 派生，不再单独维护；
- `Removing`（读写入口的快速拒绝标志）由 `Removing | Abandoned` 派生；
- `Configured` 保留（它表示"系统枚举过"，与生命周期无关）。

## 3. 作业与队列

```c
typedef enum _YUME_JOB_KIND {
    YumeJobCreate,
    YumeJobRemove,
    YumeJobRemoveAll,
    YumeJobSystemRemove,
} YUME_JOB_KIND;

typedef struct _YUME_JOB {
    LIST_ENTRY Link;
    YUME_JOB_KIND Kind;
    UINT32 TargetId;
    YUMEDISK_MESSAGE Message;      /* 建盘参数副本 */
    PVOID MediaSection;            /* 建盘的 section 引用 */
    YUMEDISK_DISK_EVENT Event;     /* 系统移除要交付的事件 */
    NTSTATUS Status;
    PKEVENT Done;                  /* 提交方等这个；系统移除为 NULL */
} YUME_JOB;
```

队列在 `DEVICE_CONTEXT` 上：`LIST_ENTRY Head` + `KSPIN_LOCK Lock` + `KEVENT Wake` + `BOOLEAN Stopping`。

**排队，不返回 BUSY。** 槽忙时新作业排在后面，提交方等自己的事件。等待时间 = 前面作业时间之和，每个作业有界，所以总等待有界。唯一保留的拒绝是"队列满"，深度按最大并发 IOCTL 数定，到不了就说明有 bug，返回 `STATUS_INSUFFICIENT_RESOURCES`。

## 4. Worker

`DiskInitializeAdapter`（PASSIVE）创建，`DiskFreeAdapterResources`（PASSIVE）停止。

```text
loop:
    wait Wake
    if Stopping and queue empty: exit
    pop job
    execute(job)
    if job->Done: KeSetEvent(job->Done)
```

`execute` 按 kind 分派，**全程 PASSIVE**：

| 作业 | 步骤 |
| --- | --- |
| Create | Empty→Creating；旧视图进延迟释放链；`MmMapViewInSystemSpace`；启动直写 worker；递增实例号、写 MediaBase；Creating→Ready；bus change |
| Remove | Ready→Removing；`DiskDeactivateTarget`；`DiskCompleteTargetPending`；`DiskFreeQueuedState`；Removing→Empty；bus change |
| RemoveAll | 对每个 target 执行上面的 Remove |
| SystemRemove | Ready→Removing；完成在途 I/O；交付 `TargetRemoved` 事件；Removing→Empty |

失败时作业自己回滚（映射成功但后续失败要 unmap），不留给调用方。

## 5. 提交方

`DiskHandleCreateDisk` / `DiskHandleRemoveDisk` / `DiskHandleRemoveAllDisks` 从"抢栅栏干活"变成"建 job、提交"，**不在 HwStartIo 里等待**。

依据（官方文档）：

- `HwStorStartIo` 的 IRQL 是 DISPATCH_LEVEL（半双工为 DIRQL），虚拟端口最多是"<= DISPATCH"，不保证 PASSIVE。
  `https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/storport/nc-storport-hw_startio`
- `KeWaitForSingleObject` 在 `Timeout = NULL` 时要求 IRQL <= APC_LEVEL 且非任意线程上下文。
  `https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-kewaitforsingleobject`
- SpNoWait 规则：*"waits ... are not performed inside StartIo."*
  `https://learn.microsoft.com/en-us/windows-hardware/drivers/devtest/storport-spnowait`

所以提交方**不等待**：作业挂上 SRB，`HwStartIo` 返回 TRUE 表示这笔 SRB 归驱动所有，由 worker 执行完再 `StorPortNotification(RequestComplete)`。这和已有的读写 SRB 是同一个模型。

副作用（正面）：`MmMapViewInSystemSpace` 现在只在 worker 的 PASSIVE 上下文里调用，原来"CreateDisk 可能跑在 DISPATCH 却调映射"的隐患一并消失。

提交方只在三种确定的情况下被拒绝：队列满、worker 已停止、worker 未创建。

## 6. PnP

### 6.1 现在的问题

`StorRemoveDevice` / `StorSurpriseRemoval` / `StorStopDevice` 和 `HwUnitControl` 的移除分支，拿不到栅栏就**静默跳过**：不结算在途 I/O、不交付 `TargetRemoved`。注释用 `SystemConfirmed` 解释成"这次通知属于旧实例"，但本质是丢事件。

### 6.2 两种处理（已定：a）

**方案 a：立即返回 `SRB_STATUS_BUSY`，让 StorPort 重试。**（采用）

依据（官方文档原文）：

- Storport Queue Management：*"If a miniport driver completes a request with a busy status (SRB_STATUS_BUSY or SCSISTAT_BUSY), the port driver will retry the request an indefinite number of times, until the request fails or is completed."*
  `https://learn.microsoft.com/en-us/windows-hardware/drivers/storage/storport-queue-management`
- 文档没有 PnP remove 的专项条款，但这条是一般性规则，重试循环在端口驱动里，属于"上游承受下游失败"。

**方案 b：保住 SRB（`HwStartIo` 返回 TRUE），等作业结束后完成。**（不采用）

- `HwStartIo` 原文只说 *"returns TRUE if the request was successfully initiated. Otherwise, it returns FALSE."*，没有允许"先挂起、之后再完成"。
- 官方 StorAHCI 示例对 `StorRemoveDevice` / `StorSurpriseRemoval` / `StorStopDevice` 全部在 `HwStartIo` 内同步置状态并立刻 `RequestComplete`。
- 文档既没禁止也没允许，属于未定义行为，不采用。

### 6.2.1 两个入口的具体处理（已实现）

| 入口 | 槽忙时 | 槽空闲时 |
| --- | --- | --- |
| PnP remove SRB（`StorRemoveDevice` / `StorSurpriseRemoval` / `StorStopDevice`） | 完成 SRB 并置 `SRB_STATUS_BUSY`，由端口驱动重试 | 就地调 `DiskSettleSystemRemove` |
| `HwUnitControl` 的 `ScsiUnitRemove` / `ScsiUnitSurpriseRemoval` | 同步回调无法返回 BUSY：提交 `YumeJobSystemRemove` 作业并**有界等待**（PASSIVE） | 同上（统一走作业） |

"槽忙" 的判定是 `DiskJobSlotBusy`：target 状态不是 Ready/Empty，或队列里有同 target 的作业、或有 RemoveAll 作业。

**结算只完成在途 I/O 并交付 `TargetRemoved`，不摘媒体视图、不改 target 状态。** 系统移除的语义是"请应用放手"，盘还在驱动里；应用卸载完之后由宿主的 `RemoveDisk` 走正常拆除。这一点和改造前的 PnP 分支行为一致。

`HwUnitControl` 的 IRQL 按 ControlType 分：`QuerySupportedControlTypes` / `Usage` / `Start` / `Remove` / `SurpriseRemoval` 是 PASSIVE，`ScsiUnitPower` / `PoFx*` 是 DISPATCH。移除分支在 PASSIVE，可以等待。

### 6.3 其它 PnP 面

- **意外移除**：直接把 target 标 `Abandoned`，排队中的作业以 `STATUS_CANCELLED` 完成，视图交给延迟释放链。
- **`ScsiStopAdapter`**：现在什么都不做。需要停止 worker：置 `Stopping`、唤醒、等在执行的作业结束、完成排队作业。
- **`HwResetBus`**：不动作业槽，只暂停直写（保持现状）。
- **复用窗口**：Remove 作业把状态置 `Empty` 后 target 就可复用，旧视图仍在延迟释放链里。这个窗口和现在一致。

## 7. 删除清单

| 删除 | 原因 |
| --- | --- |
| `LifecycleBusy` 及 `DiskTryAcquireTargetLifecycle` / `DiskReleaseTargetLifecycle` | 由状态机取代 |
| `DiskTryAcquireAllTargetLifecycles` / `DiskReleaseAllTargetLifecycles` | RemoveAll 变成一个作业 |
| `DiskHandleCreateDisk` / `DiskHandleRemoveDisk` / `DiskHandleRemoveAllDisks` 里的 BUSY 分支 | 作业排队，不再拒绝 |
| `adapter.c` 两处"拿不到栅栏就跳过" | 改成立即 BUSY 或保住 SRB |
| `Removing` 的独立维护 | 由状态派生 |

## 8. 迁移步骤

1. 加状态、队列、worker，但不接线（编译通过）。
2. Create 走作业；删掉 Create 路径的栅栏与 BUSY。
3. Remove 走作业；删掉 Remove 路径的栅栏与 BUSY。
4. RemoveAll 走作业；删掉 `*AllTargetLifecycles`。
5. PnP 两处改为方案 a 或 b。
6. 删 `LifecycleBusy`，收尾。

每步都能单独编译和验证。

## 9. 待定

1. **仍未决**：`ScsiStopAdapter` 的停止语义。当前实现里 worker 只在
   `HwFreeAdapterResources` 停，`ScsiStopAdapter` 什么都不做；要不要在 StopAdapter
   就先停（它会先于 Free 被调用）没有定。
2. **未决**：`HwUnitControl` 移除分支在 PASSIVE 等作业完成；端口驱动不会重试这个
   回调，等待本身有界，但没有文档说明端口驱动对这个回调有没有自己的耐心。
3. **已接受**：单 worker 串行——一个慢 create 会挡住别的 target 的 remove。出现
   实际问题再按 target 分片。
4. **已解决**：PnP 用方案 a（返回 BUSY 由端口驱动重试），依据见 §6.2。
