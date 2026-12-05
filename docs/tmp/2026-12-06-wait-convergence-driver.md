# 内核/驱动栈阻塞等待与收束审计

- 日期：2026-12-06
- 范围：`windows/AppKernel/src/**`、`windows/AppKernel/include/appkernel.h`、`windows/YumeDiskKMDF/YumeDiskKMDF/**`、`windows/YumeDiskSCSI/YumeDiskSCSI/**`、`windows/shared/yumedisk_proto.h`
- 方法：只读审计；未修改源码，未运行构建/测试，未提交。等待点按函数名/结构体成员名定位，不写行号。
- 快照说明：`windows/AppKernel/src/session/*`、`src/disk/*`、`src/common/internal.h` 在审计时正被另一个代理改成句柄/引用计数，工作区处于未提交的中间状态。本文以 2026-12-06 工作区快照为准，并以 `include/appkernel.h`/`AppKernel-SDK文档.md` 的公开契约为最终语义来源；接手时须重新核对。
- 术语：
  - **下游**：执行阻塞等待的一方。
  - **上游**：必须产生信号/释放锁/完成 I/O，让下游条件变为真的一方。
  - **收束**：上游在有限步内必然推进下游等待条件为真，不依赖下游先归还下游正在等的东西，不依赖外部宿主/用户再做一个动作。
- 分类：
  - **A** 上游干净，等待可保留无界，只需补 debug 预算 + YDDR 探针覆盖。
  - **B** 上游不干净（缺陷），必须先修上游。
  - **C** 外部/存储栈依赖，需要显式超时或明确标记盲区。
  - **D** no-return 契约，收不干净就不返回，必须写明契约。

---

## 0. 结论摘要

### 0.1 计数

| 归属 | 条数 | 说明 |
| --- | --- | --- |
| A | 33 | 上游已能保证推进；多数缺 debug 预算或缺探针，少数两者都有 |
| B | 6 | 2 条确定缺陷 + 3 条条件性缺陷（依赖取消/心跳/预算一致性）+ 1 条与 KM-10 同源的锁条目 |
| C | 9 | 外部介质、系统存储栈、宿主线程或调用方超时 |
| D | 4 | 已写或必须写 no-return 契约 |
| 合计 | 52 | 含 AppKernel 17 条等待 + 4 条锁等待，KMDF 11 + 2，SCSI 12 + 4，补充 B 2 条 |

> 计数口径：`KM-L01` 是 `KM-10` 的锁视角重复条目，根因同一个；按根因去重后 B 类是 5 个根因。最终汇报的“B 类最关键 5 条”按根因列。

### 0.2 等待环

识别 **9 条环状链条**：

- 5 条已被当前执行顺序、宿主契约或显式超时打破（X-1 到 X-5；其中 X-5 只由 3 秒超时打破，不是收束）；
- 4 条仍然存在或条件性成立（X-6 到 X-9）：
  - **X-6** SCSI 媒体 worker 缺页 ↔ rundown/线程 join：真实的无界外部依赖。
  - **X-7** KMDF `SessionLock` 持锁跨同步 detach ↔ watchdog/控制入口：可挡住关闭选举。
  - **X-8** AppKernel 心跳 join ↔ 同步 IOCTL 取消：取消语义不可证明。
  - **X-9** AppKernel `REMOVE_DISK` 重试 ↔ KMDF watchdog close：`DELETE_PENDING` 的退出主要靠心跳把 transport 置 broken 或控制句柄关闭，二者都可能被 X-7/X-8 拖住。

### 0.3 最重要的事实

1. AppKernel 盘级等待的“上游干净性”总体成立：worker 停机前先发停止信号、REMOVE_DISK 先于 join、`LifecycleLock` 的共享/独占顺序正确、close 在释放独占门之后才等 pin。已知清单（两次 join、回调排空、teardown/sweep、REMOVE_DISK 重试、WaitStage 探针）基本正确，缺的是**会话级**等待的探针/预算，以及“谁在等门”的可见性。
2. 真正未收口的地方不在数据面等待，而在**控制面取消语义**和**跨层锁/等待组合**：
   - KMDF 控制队列没有 `WdfRequestMarkCancelable`/取消处理，AppKernel 的 `CancelSynchronousIo` 不能证明能打断一个卡在 SCSI 的同步命令。
   - KMDF 打开失败路径在持有 `SessionLock` 时调用同步 detach，release 下无界；watchdog 需要同一把锁才能发起关闭。
3. `AkClose` 至少三处无界等待（heartbeat join、REMOVE_ALL 重试、pin 排空）不在 YDDR `appkernel-disk-wait` 探针范围内；`AkDiskCreate` 持共享门跨同步 `CREATE_DISK` 也没有阶段探针。release 挂起时只能看到“某个盘 Idle”，看不到阻塞点。
4. 数据面队列没有“阻塞入队”形态：AppKernel response/notice 队列按需扩容，失败即置 Broken；KMDF slot 池超过硬上限返回 `DEVICE_BUSY`；SCSI 队列由 slot 数量形成背压，入队不阻塞。因此本层不存在有界队列阻塞入队的等待。

---

## 1. 等待环清单

### X-1 REMOVE_DISK 与 worker join 的顺序环（已被顺序打破）

```text
AppKernel AkDiskRemove
  等 worker join（AkDiskStopWorkers）
    -> worker 等 WaitForSingleObject(AsyncIo.Overlapped.hEvent)
      -> SCSI target 还持有 pending read/write SRB，只有 DiskDeactivateTarget /
         DiskCompleteTargetPending 才完成
        -> REMOVE_DISK 还没发（如果先 join 的话）
          -> 回到 AppKernel 等 join
```

- 当前打破方式：`AkDiskRemove` 先 `AkDiskSignalWorkerStop`，再同步重试 `AkProtocolRemoveDisk`，拿到确定结果后才 `AkDiskTeardownEntry` → `AkDiskStopWorkers`。SCSI `DiskHandleRemoveDisk` 在 `DiskDeactivateTarget` 后强制 `DiskCompleteTargetPending`，worker 的在飞 IOCTL 因此完成。
- 位置：`windows/AppKernel/src/disk/lifecycle/lifecycle.c` 的 `AkDiskRemove`；`windows/YumeDiskSCSI/YumeDiskSCSI/control/control.c` 的 `DiskHandleRemoveDisk`。
- 结论：当前无环；任何“先 join 再 REMOVE_DISK”的重排都会重新形成环。

### X-2 AkClose 独占门 ↔ worker 回调里的 remove/create（被宿主契约打破）

```text
AkClose 持 LifecycleLock 独占，sweep 等 worker join
  -> worker 在宿主回调里同步调用 AkRemoveDisk/AkCreateDisk
    -> AkRemoveDisk/AkCreateDisk 先 lookup+pin，再等 LifecycleLock 共享
      -> AkClose 等 worker 退出，worker 等共享门
```

- 当前打破方式：SDK §8.5 明确禁止在任一 `AK_DISK_OPS` 回调里调用 `AkClose`/`AkRemoveDisk`；`AkNotifyDiskDataChanged`/`AkReportStagingAdopted` 被特意设计为不取 `LifecycleLock`（见 `AkDiskNotifyDataChanged`/`AkDiskReportStagingAdopted` 注释），避免 worker 回调栈与 close 独占门互等。
- 风险：API 本身不阻止宿主违约；违规时是硬死锁。
- 结论：契约环，D 类契约必须保持。

### X-3 AkClose 独占门 ↔ pin 排空（已被顺序打破）

```text
AkClose 持 LifecycleLock 独占
  -> AkSessionWaitForFinalRef 等 Refs==1
    -> 一个 remove 已 pin 住 entry，阻塞在 LifecycleLock 共享
      -> remove 不归还 pin，close 不放门
```

- 当前打破方式：`AkSessionClose` 在 sweep/retire 之后**先释放独占门**，再调用 `AkSessionWaitForFinalRef`；remove 拿到共享门后看到 entry retired，释放门并 unpin。
- 位置：`windows/AppKernel/src/session/session.c` 的 `AkSessionClose`；`windows/AppKernel/src/session/session_handle.c` 的 `AkSessionWaitForFinalRef`。
- 结论：当前无环；如果把 `WaitForFinalRef` 移进独占门，立即形成环。

### X-4 KMDF close 的 drain-before-sweep 环（已被顺序打破）

```text
ControlSessionCloseOwner
  等 InFlightRequestCount / PendingSlotCount 归零
    -> slot 完成依赖 SCSI DiskCompleteTargetPending / DiskFreeQueuedState
      -> 这些只在 RemoveAllDisks 里执行
        -> 如果先 drain 再发 cleanup，环
```

- 当前打破方式：`ControlSessionCloseOwner` 先 `ControlSendSessionCleanup`，再 `ControlSessionDrainInFlightIo`/`ControlSessionDrainPendingSlots`。
- 位置：`windows/YumeDiskKMDF/YumeDiskKMDF/session/session.c` 的 `ControlSessionCloseOwner`；`windows/YumeDiskSCSI/YumeDiskSCSI/control/control.c` 的 `DiskHandleRemoveAllDisks`。
- 结论：当前无环；顺序是契约（`close-invariants.md` I2/I7）。

### X-5 StopPending 等待 ↔ AppKernel 事件 worker 拆除（仅被 3 秒超时打破）

```text
SCSI flush worker DiskWaitStopAck 等 AdoptAckEvent
  -> ack 由 AppKernel event worker 收 StopPending 后回调宿主的 on_event 产生
    -> 宿主调用 AkReportStagingAdopted 经 KMDF 到 SCSI
      -> AppKernel AkClose 先停 event worker / 拆盘后，这条链断开
        -> DiskWaitStopAck 只能等 3 秒超时
```

- 当前打破方式：`YUME_STOP_ACK_TIMEOUT_MS = 3000`；超时按弹出失败完成 SRB，不清除 app 侧状态以外的任何 owner。
- 位置：`windows/YumeDiskSCSI/YumeDiskSCSI/queue/lifecycle/flush/stop.c` 的 `DiskWaitStopAck`；`windows/AppKernel/src/disk/event/event.c` 的 `AkDiskEventWorkerThreadProc`。
- 结论：不是收束环，是**超时打破**的环。
- 2026-12-06 归类修正：SCSI 无法强制宿主开口（应用可能已退出或卡住），按"等待方能不能强制"的判据，发起方必须给自己一个确定结果，归 D，不再作为欠账追究。判据见[开发原则 · 极简核心](../../development/development-principles.md)。

### X-6 SCSI 媒体 worker 缺页 ↔ rundown / 线程 join（仍然存在）

```text
DiskShutdownMediaWorker 等 ThreadObject 退出
  -> DiskMediaWorkerThread 可能在 DiskPrepareMediaStaging -> MmProbeAndLockPages
     缺页，等待远端介质提供者/网络文件
    -> 同时 DiskReleaseDetachedStorage 的 ExWaitForRundownProtectionRelease
      等所有 direct 请求 ExReleaseRundownProtection
      -> 请求只有 worker 完成拷贝后才释放
        -> 回到 shutdown 等 worker
```

- 位置：`windows/YumeDiskSCSI/YumeDiskSCSI/media/worker.c` 的 `DiskMediaWorkerThread`/`DiskShutdownMediaWorker`；`windows/YumeDiskSCSI/YumeDiskSCSI/core/protocol.c` 的 `DiskReleaseDetachedStorage`。
- 状态：外部介质依赖导致的无界等待；没有 debug 预算、没有 YDDR 探针、没有超时。属于 C，但影响 SCSI adapter 卸载/重建的可见性，建议至少补 debug 阶段快照。

### X-7 KMDF SessionLock 持锁跨同步 detach ↔ watchdog（仍然存在）

```text
ControlSessionTryOpen 失败路径
  持 WdfWaitLock(SessionLock)
    -> ControlCloseMiniportHandle -> ControlDetachMiniportEndpoint -> 同步 miniport IOCTL 等待
      -> release 下 TimeoutMs = CTRL_WAIT_INFINITE_MS，无界
watchdog/ControlSessionHeartbeat 需要同一把 SessionLock
  -> 拿不到锁，无法更新/触发关闭
```

- 位置：`windows/YumeDiskKMDF/YumeDiskKMDF/session/session.c` 的 `ControlSessionTryOpen`（`ControlTransportRuntimeStart` 失败与 `ControlAttachMiniportEndpoint` 失败两个分支）；`ControlEvtSessionWatchdogTimer`/`ControlSessionHeartbeat` 的 `WdfWaitLockAcquire(fileContext->SessionLock, NULL)`。
- 状态：不是严格的双向环（detach 不依赖 watchdog），但 `SessionLock` 是 watchdog 的唯一入口；miniport 不应答时 watchdog 永久拿不到锁，关闭 owner 无法被选举。属于 B。
- 契约冲突：`close-invariants.md` 第 5 节第 8 条明确“不要在持有 SessionLock 时等待 owner”，本路径等于在持有 SessionLock 时等待外部命令。

### X-8 心跳线程 join ↔ 同步 IOCTL 取消（条件性存在）

```text
AkSessionStopHeartbeat
  SetEvent(StopEvent) 只能唤醒在 WaitForSingleObject 上的心跳
  CancelSynchronousIo 尝试打断 AkProtocolSendHeartbeat 的同步 DeviceIoControl
    -> KMDF 控制队列没有 WdfRequestMarkCancelable/EvtIoCanceledOnQueue
      -> IRP 卡在 SCSI/存储栈时是否可取消不可证明
        -> WaitForSingleObject(HeartbeatThread, INFINITE) 可能永远不返回
```

- 位置：`windows/AppKernel/src/session/session.c` 的 `AkSessionStopHeartbeat`/`AkSessionHeartbeatThreadProc`；`windows/AppKernel/src/protocol/message/message.c` 的 `AkProtocolSendMessage`（`GetOverlappedResult(..., TRUE)`）；`windows/YumeDiskKMDF/YumeDiskKMDF/control/ioctl.c`/`device/device.c` 的队列配置。
- 状态：A 类逻辑依赖一个未验证的内核取消语义；按当前证据归 B（条件性）。
- 历史：心跳与同步发送从 `4791b3bf` 起就是 INFINITE join；`CancelSynchronousIo` 同期加入，但没有 KMDF 侧取消实现。

### X-9 REMOVE_DISK 重试 ↔ KMDF watchdog close（条件性存在）

```text
AppKernel AkDiskRemove 持 LifecycleLock 共享，循环重试 REMOVE_DISK
  -> KMDF watchdog close 已置 ControlEndpointClosing
    -> SCSI DiskHandleIoControlSrb 对 REMOVE_DISK 返回 DELETE_PENDING
      -> AkDiskRemove 把 DELETE_PENDING 当作可重试，继续重试
        -> 退出条件 AkSessionIsTransportAvailable 仍为真
          -> 主要靠心跳失败把 AppKernel transport 置 broken，或 KMDF 最终关闭
             控制句柄后 IOCTL 返回失败
            -> 心跳线程可能正卡在 X-8 / 被 X-7 挡住
```

- 位置：`windows/AppKernel/src/disk/lifecycle/lifecycle.c` 的 `AkDiskRemove`/`AkDiskRemoveStatusIsRetryable`；`windows/YumeDiskKMDF/YumeDiskKMDF/session/session.c` 的 `ControlSessionCloseOwner`；`windows/YumeDiskSCSI/YumeDiskSCSI/control/control.c` 的 `DiskHandleIoControlSrb` 的 `ControlEndpointClosing` 分支。
- 状态：不是确定的死锁（每次重试是短命令，close 的 in-flight 计数能看到 0），但**活性依赖心跳定时器**；心跳一旦被 X-7/X-8 卡住，remove 永不退出。归 B（条件性）。
- 注：AppKernel 自己的 `AkClose` 不会与 remove 并发到这一步，因为独占门在 remove 完成前拿不到；问题只发生在 KMDF watchdog/外部文件清理独立发起 close 时。

---

## 2. 逐条明细

> 说明：同一函数内多个等待形态如果收束条件相同，合并为一条；锁按“锁类 + 最长持锁路径”列，不把每个短临界区展开。

### 2.1 AppKernel 等待

#### [AK-01] 盘 worker 停机 join（release 无界）
- 位置：`windows/AppKernel/src/disk/worker/worker.c`，`AkDiskStopWorkers` → `AkDiskJoinAllWorkersInfinite` / `AkDiskJoinThreadBounded`
- 等待形态：线程 `WaitForSingleObject(thread, INFINITE)`（release）；debug 有界 join
- 下游：`AkDiskTeardownEntry` / `AkDiskReleaseResources` / `AkSessionSweepDisksLocked` 的调用线程
- 上游：read/write/event worker 自己。停止信号由 `AkDiskSignalWorkerStop` 设 `StopEvent`；worker 每轮检查 `AkDiskIsStopRequested`，停机后 `CancelIoEx` 在飞 IOCTL，驱动侧由 REMOVE_DISK/REMOVE_ALL 完成 pending slot，事件 hEvent 被 signal 后 worker 退出
- 上游是否干净：**是（条件性）**。`AkDiskRemove` 先发 REMOVE_DISK、`AkSessionClose`/`RemoveAll` 先发 REMOVE_ALL，再 join；SCSI `DiskHandleRemoveDisk`/`DiskHandleRemoveAllDisks` 保证 `DiskDeactivateTarget` + `DiskCompleteTargetPending`/`DiskFreeQueuedState`。条件是 `CancelIoEx` 或在飞 IOCTL 的完成确实送达；控制句柄已失效时依赖 I/O manager 以设备移除完成
- 当前兜底：debug 两阶段（5 秒预算 → 关宿主回调闸门 → 再 5 秒 → `DebugBreak`）；`AkDiskWaitStageStopWorkersJoin`/`HostCallbackDrain`/`StopWorkersRejoin`；YDDR `appkernel-disk-wait` 覆盖；release 无预算
- 历史：`d27ffcd6` 引入 5 秒有界停机和 `AkDiskStopWorkersBounded`（超预算保留盘对象）；`32adc277` 删除保留/Abandoned 分支，改成“全部退出或不返回”；`f572e8cc` 加 WaitStage 探针和 worker 计数
- 归属：**A**。上游已干净；剩下的只是“取消送达”这一外部条件，已由 D 的 no-return 兜底

#### [AK-02] debug 停机 fatal 的永久驻留
- 位置：`windows/AppKernel/src/disk/worker/worker.c`，`AkDiskStopWorkersFatal`
- 等待形态：`DebugBreak` 后建一个永不 signal 的事件并 `WaitForSingleObject(..., INFINITE)`，失败时退回 `Sleep(60000)` 死循环
- 下游：停机调用线程
- 上游：无。设计上不再推进
- 上游是否干净：**否（有意）**
- 当前兜底：debug 快照（`State.LastError = TIMEOUT`）+ 调试断点；release 不编译
- 历史：`32adc277` 把“保留盘对象”改为 fatal；`f572e8cc` 在 fatal 前保留 Rejoin 阶段可见
- 归属：**D**。no-return 契约已写在 `internal.h` 与 `docs/projects/driver/README.md`；应在 SDK/设计文档补“debug 断点后仍不返回”

#### [AK-03] 宿主回调排空轮询
- 位置：`windows/AppKernel/src/disk/worker/worker.c`，`AkDiskStopWorkers` 超预算后的 `AkDiskBlockHostCallbacks` + `while (!AkDiskHostCallbacksIdle) Sleep(10ms)`
- 等待形态：重试 `Sleep` 循环（无期限）
- 下游：停机调用线程
- 上游：已进入宿主回调的 worker；`AkDiskLeaveHostCallback` 递减 `HostCallbacksActive`。归还类回调走 `AkDiskEnterHostCallbackMustRun`，即使闸门关闭也会执行并登记
- 上游是否干净：**否/条件性**。宿主回调没有时间保证（慢读、宿主锁、网络介质）；`docs/projects/driver/README.md` 明确“无期限等待”
- 当前兜底：`AkDiskWaitStageHostCallbackDrain` + `HostCallbacksActive` 探针；没有超时
- 历史：`d27ffcd6` 引入闸门与排空；`32adc277` 补齐写路径闸门与 MustRun；`f572e8cc` 加阶段探针
- 归属：**D**。契约已写，但需在 SDK §8.5 明确“回调不返回，关闭就不返回”

#### [AK-04] 心跳线程 join
- 位置：`windows/AppKernel/src/session/session.c`，`AkSessionStopHeartbeat`
- 等待形态：线程 `WaitForSingleObject(HeartbeatThread, INFINITE)`
- 下游：`AkSessionClose` / `AkSessionDestroy`
- 上游：心跳线程自己。`SetEvent(StopEvent)` 唤醒 `WaitForSingleObject(StopEvent, HeartbeatIntervalMs)`；`CancelSynchronousIo` 试图打断 `AkProtocolSendHeartbeat` 的同步 IOCTL
- 上游是否干净：**否（条件性）**。心跳在同步 `DeviceIoControl` 里时，`SetEvent` 无效；`CancelSynchronousIo` 只对支持取消的 IRP 生效。KMDF 控制队列没有 `WdfRequestMarkCancelable`/`EvtIoCanceledOnQueue`，SCSI/存储栈卡住时无法证明心跳线程会退出
- 当前兜底：无预算、无探针；`AkClose` 日志只有 begin/finish
- 历史：`4791b3bf` 建立心跳与 INFINITE join；`8f900e9a` 为 winapi 覆盖审计加入 `CancelSynchronousIo`；`f572e8cc` 之后仍未补预算
- 归属：**B**（确定缺陷）。必须先补 KMDF 控制队列取消语义，或至少给心跳同步发送加 debug 超时/断点与阶段探针

#### [AK-05] 会话 pin 排空（条件变量）
- 位置：`windows/AppKernel/src/session/session_handle.c`，`AkSessionWaitForFinalRef`；`AkSessionReleaseEntry` / `AkSessionRetireEntry`
- 等待形态：`SleepConditionVariableSRW(PinDrainCondition, PinLock, INFINITE, 0)`
- 下游：`AkSessionClose` owner
- 上游：所有 pin 持有者归还。`AkSessionReleaseEntry` 在 `PinLock` 内递减并在 `Refs <= 1` 时 `WakeAllConditionVariable`；`AkSessionRetireEntry` 归还句柄表引用；close 在独占门内两次 `SetEvent` 唤醒 response/notice 等待者；盘 entry 释放时归还它的会话引用
- 上游是否干净：**是**。close 先 retire 会话 entry（新 lookup 失败）、释放独占门（remove 不再被门挡住）、唤醒消费者；剩余的 pin 都是短查询或 remove/notify/report，remove 拿到共享门后看到 retired 会立即 unpin。无等待环（X-3）
- 当前兜底：无 debug 预算、无会话级探针（YDDR 只覆盖盘级 WaitStage）
- 历史：工作区 2026-12-06 未提交的会话句柄化引入；设计见 `docs/tmp/2026-12-06-aksession-handle-refactor.md` §3.2/§5.4、G2/G4；`f572e8cc` HEAD 还没有这个等待
- 归属：**A**。上游已干净；必须补 debug 预算 + 会话级 probe（至少日志/阶段）

#### [AK-06] REMOVE_DISK 退避重试
- 位置：`windows/AppKernel/src/disk/lifecycle/lifecycle.c`，`AkDiskRemove` 的 `for (;;)` + `Sleep(AK_DISK_REMOVE_RETRY_DELAY_MS)`
- 等待形态：重试 `Sleep` 循环（10 ms，无上限）
- 下游：调用 `AkRemoveDisk` 的宿主/BackendRust 拆除线程
- 上游：SCSI `DiskHandleRemoveDisk`。它要么 `STATUS_DEVICE_BUSY`（target 生命周期栅栏被 CreateDisk/RemoveDisk/PnP 持有），要么 `NOT_FOUND`，要么 `DiskDeactivateTarget` 成功后强制完成 pending 并返回成功。栅栏持有者都是有限步、不等待外部 I/O 的入口
- 上游是否干净：**是（条件性，见 AK-19）**。SCSI 的栅栏路径本身无等待；但 `DELETE_PENDING` 的退出依赖会话 transport 变为不可用，见 X-9
- 当前兜底：`AkDiskWaitStageRemoveDiskRetry` + `StageElapsedMs`；没有 debug 预算/断点
- 历史：`32adc277` 删除“单次尝试 + TIMEOUT 保留盘对象”，改为无上限重试；`f572e8cc` 加阶段探针；设计理由见 `docs/tmp/2026-12-04-close-pause-lifecycle.md`
- 归属：**A**（正常路径）；`DELETE_PENDING` 分支的条件性缺陷另列 **AK-19 / B**

#### [AK-07] REMOVE_ALL 退避重试
- 位置：`windows/AppKernel/src/session/session.c`，`AkSessionRemoveAllDisksWithRetry`
- 等待形态：重试 `Sleep` 循环（10 ms，无上限）
- 下游：`AkSessionClose` / `AkSessionRemoveAllDisks`，且**持有 `LifecycleLock` 独占**
- 上游：SCSI `DiskHandleRemoveAllDisks`。all-or-nothing 取全部 per-target 栅栏；取不到返回 `DEVICE_BUSY`，取到后停用、完成 pending、摘 posted 批、清 session
- 上游是否干净：**是（条件性）**。栅栏持有者有限；但重试期间独占门挡住所有 create/remove，若 SCSI 永不返回 BUSY 以外的结果或栅栏泄漏，close 永不推进
- 当前兜底：没有会话阶段探针；日志只有 `AkClose: close session command failed`；debug 无预算
- 历史：`32adc277` 引入；`docs/tmp/2026-12-04-close-pause-lifecycle.md` 记录“BUSY 不改变状态，原样重发”
- 归属：**A**；但这是**会话级探针最大盲区**，行动计划要求补 `RemoveAllRetry` 阶段

#### [AK-08] response 队列等待
- 位置：`windows/AppKernel/src/event/event.c`，`AkResponseWait`
- 等待形态：`WaitForSingleObject(ResponseQueue.WaitEvent, timeout_ms)`
- 下游：宿主消费线程
- 上游：`AkResponseQueuePush`（worker/track/lifecycle）在 `session->Lock` 内 `SetEvent`；`AkSessionClose` 在 sweep 前和 retire 后各 `SetEvent` 一次
- 上游是否干净：**是**。队列 push 必在有限步内发生（或盘失败收口）；close 的双唤醒保证等待者能归还 pin；pin 排空后才 `CloseHandle`
- 当前兜底：超时由调用方给出（SDK 语义）；关闭时有两次唤醒；无额外 debug 预算
- 历史：`4791b3bf` 建立；`f572e8cc` 之前 close 的顺序有 UAF，工作区句柄化后修复（见 `2026-12-06-aksession-handle-refactor.md` Q4）
- 归属：**A**

#### [AK-09] session notice 队列等待
- 位置：`windows/AppKernel/src/event/event.c`，`AkSessionNoticeWait`
- 等待形态：`WaitForSingleObject(SessionNoticeQueue.WaitEvent, timeout_ms)`
- 下游：宿主消费线程
- 上游：`AkSessionNoticeQueuePush` / `PushBroken`；close 的两次 `SetEvent`
- 上游是否干净：**是**；与 AK-08 同构，`BrokenQueued` 只入队一次
- 当前兜底：调用方超时；close 唤醒；无 debug 预算
- 历史：同 AK-08
- 归属：**A**

#### [AK-10] 同步控制 IOCTL（生命周期/notify/report/heartbeat）
- 位置：`windows/AppKernel/src/protocol/message/message.c`，`AkProtocolSendMessage`（`DeviceIoControl` + `GetOverlappedResult(..., TRUE)`）；`AkProtocolSendShortCommand`
- 等待形态：同步 IOCTL/IRP 等待，无超时
- 下游：`AkDiskRemove`、`AkDiskCreate`、`AkDiskNotifyDataChanged`、`AkDiskReportStagingAdopted`、`AkSessionClose`、心跳线程
- 上游：KMDF `ControlEvtIoDeviceControl` → `ControlProxyMessage` → KMDF `ControlProxyCommand` → SCSI `DiskHandleIoControlSrb`。生命周期命令是同步代理，SCSI 在锁外完成 SRB；slot 命令走异步
- 上游是否干净：**条件性**。正常路径 SCSI 控制命令都是有限步、不等待外部 I/O；但存储栈/微端口卡住时无超时。`YUMEDISK_MINIPORT_TIMEOUT_SEC = 3600`，KMDF 同步精发实际是 1 小时
- 当前兜底：`AkDiskWaitStageRemoveDiskRetry` 只能覆盖 REMOVE_DISK 循环的外层；CREATE_DISK/Notify/Report/heartbeat 的单个 IOCTL 没有阶段探针；`AkDiskCreate` 还持共享门跨这个等待
- 历史：`4791b3bf` 建立；`c4e1a6de` 抽出协议传输层；`ccf8322c` 拆组件。一直是同步无超时
- 归属：**C**（外部存储栈），但诊断缺口按 **AK-18 / B（条件性）** 处理

#### [AK-11] 控制设备打开重试
- 位置：`windows/AppKernel/src/protocol/control/control.c`，`AkProtocolOpenControlDevice`
- 等待形态：`Sleep(100ms)` 重试，总 deadline 2 秒
- 下游：`AkOpen`/`AkQueryComponentVersions`
- 上游：设备接口出现/可打开
- 上游是否干净：**是（有界）**；2 秒后返回 `NOT_FOUND`/最后错误
- 当前兜底：显式 2 秒超时
- 历史：`4791b3bf` 建立；`ccf8322c` 拆分
- 归属：**C**（环境依赖）但已有超时，不需要改

#### [AK-12] 读 worker 事件等待 + 超时冲刷
- 位置：`windows/AppKernel/src/disk/read/worker/worker.c`，`AkDiskReadWorkerThreadProc`
- 等待形态：`WaitForSingleObject(AsyncIo.hEvent, 0/10..200ms)` + `Sleep(wait_ms)`；超时后发 `AkProtocolFlushReadBatches`
- 下游：读 worker
- 上游：SCSI `DiskHandleReadBatchIoctl` 在窗口内完成/被 flush，或 `AkDiskStopRequested`
- 上游是否干净：**是**。等待有界（10/20…200ms），每轮重查 StopEvent；停机由 CancelIoEx + REMOVE_DISK/REMOVE_ALL 完成
- 当前兜底：有界轮询；停机 join 探针
- 历史：`54dc5142` 引入批读；`c8a9efb5`/`04de8a90` 调整批与冲刷；`f572e8cc` 加停机探针
- 归属：**A**

#### [AK-13] 写 worker 多事件等待 + 超时冲刷
- 位置：`windows/AppKernel/src/disk/write/worker/worker.c`，`AkDiskWriteWorkerThreadProc`
- 等待形态：`WaitForMultipleObjects(wait_count, handles, FALSE, 10..200ms)` + `Sleep`
- 下游：写 worker
- 上游：SCSI `DiskHandleWriteBatchIoctl` / `DiskFlushWriteBatches` 完成批，或停机
- 上游是否干净：**是**；`AkDiskValidateParams` 在建盘前拒绝超过 `MAXIMUM_WAIT_OBJECTS` 的配置
- 当前兜底：有界轮询；停机 join 探针
- 历史：`c8a9efb5` 引入写批；`f572e8cc` 加停机探针
- 归属：**A**

#### [AK-14] event worker 轮询
- 位置：`windows/AppKernel/src/disk/event/event.c`，`AkDiskEventWorkerThreadProc`
- 等待形态：`WaitForSingleObject(AsyncIo.hEvent, 10ms)` / `Sleep(10ms)`
- 下游：event worker
- 上游：SCSI `DiskHandleSubmitEventSlotIoctl` 完成事件槽；停机由 CancelIoEx + `CancelSlot`
- 上游是否干净：**是（条件性同 AK-01）**；有界轮询，每轮检查 StopEvent
- 当前兜底：有界轮询；join 探针
- 历史：`ab3913d0` / `956a638f` 事件槽与 StopPending；`f572e8cc` 探针
- 归属：**A**

#### [AK-15] 必须执行的宿主归还回调
- 位置：`windows/AppKernel/src/disk/state/state.c` 的 `AkDiskEnterHostCallbackMustRun`；调用点 `disk/write/slot/batch.c` 的 `AkDiskReleaseWriteBatchTargets`、`disk/write/slot/stage.c` 的 `AkDiskReleaseWriteSlotBuffer`
- 等待形态：同步宿主回调（信号量/租约归还），不是内核等待原语
- 下游：停机/拆除线程（等待 `HostCallbacksActive` 归零）
- 上游：宿主 `release_write_slot_buffer` / `release_write_targets`
- 上游是否干净：**否（由宿主决定）**；设计选择是无期限等
- 当前兜底：`AkDiskWaitStageHostCallbackDrain` + `HostCallbacksActive`
- 历史：`32adc277` 引入 MustRun；`f572e8cc` 加探针
- 归属：**D**。宿主契约必须写明：归还回调返回前，拆盘/close 不返回

#### [AK-16] 停机判断的零超时查询
- 位置：`windows/AppKernel/src/disk/state/state.c`，`AkDiskIsStopRequested`
- 等待形态：`WaitForSingleObject(StopEvent, 0)`
- 下游：所有 worker 循环
- 上游：`AkDiskSignalWorkerStop` 的 `SetEvent`
- 上游是否干净：**是**；非阻塞
- 当前兜底：不需要
- 历史：随 worker 停机模型引入
- 归属：**A**

#### [AK-17] idle worker 的 StopEvent INFINITE 等待（死代码）
- 位置：`windows/AppKernel/src/disk/worker/worker.c`，`AkDiskIdleWorkerThreadProc`
- 等待形态：`WaitForSingleObject(StopEvent, INFINITE)`
- 下游：理论上的 idle worker
- 上游：`AkDiskSignalWorkerStop`
- 上游是否干净：**是**
- 当前兜底：当前 `AkDiskStartWorkerArray` 在 `SlotCount == 0` 时把线程句柄置 NULL、不创建线程，因此该过程不会被启动；属于死代码
- 历史：早期 worker 骨架遗留
- 归属：**A**（建议删除或注明）

### 2.2 AppKernel 锁等待

#### [AK-L01] 会话 LifecycleLock 的共享/独占获取
- 位置：`windows/AppKernel/src/session/session.c`、`disk/lifecycle/lifecycle.c`、`common/internal.h` 的 `AK_SESSION.LifecycleLock`
- 等待形态：`AcquireSRWLockShared/Exclusive`
- 下游：`AkDiskCreate`（共享）、`AkDiskRemove`（共享）、`AkSessionRemoveAllDisks`/`AkSessionClose`/`AkSessionDestroy`（独占）
- 上游：当前持门者。最长的持门路径是 `AkDiskRemove` 的重试循环 + teardown join（共享）、`AkSessionClose` 的 heartbeat join + REMOVE_ALL + sweep join（独占）、`AkDiskCreate` 的两个同步控制命令（共享）
- 上游是否干净：**是（按顺序）**。notify/report/查询不取门，避免 worker 回调与 close 互等；close 在放门后才等 pin；remove 先 pin 后取门。持门者自身依赖的 SCSI 控制命令不依赖等门者
- 当前兜底：没有“谁在等门”的探针；`AkDiskWaitState` 只显示持门者内部阶段（如果有）
- 历史：`f572e8cc` 引入 `TeardownLock`；2026-12-06 工作区改名为 `LifecycleLock` 并加共享/独占语义；设计见 AK_DISK 文档 §3.4/AK_SESSION 文档 §4
- 归属：**A**；诊断上需要“门等待阶段”

#### [AK-L02] Session.Lock / Disk.Lock / WriteTrackLock
- 位置：`AK_SESSION.Lock`（`AkSessionRecordCommandFailure`、`AkSessionAcquireTransport`、队列、链表注册）；`AK_DISK.Lock`（`AkDiskRecord*`、状态查询/置位）；`AK_DISK.WriteTrackLock`（`AkDiskApplyWriteAckResult`、`AkDiskEmitWriteFinalEvent`、teardown 清链）
- 等待形态：`AcquireSRWLockShared/Exclusive`
- 下游：控制面/worker/查询
- 上游：持锁者只做字段拷贝/状态转移，临界区短；`AkDiskRecordCommandFailure` 固定 `Session.Lock -> Disk.Lock`，没有反向嵌套；`AkDiskPrepareNotifyDataChanged` 在 `Disk.Lock` 内只读，放锁后才取 `Session.Lock`
- 上游是否干净：**是**
- 当前兜底：无（短锁不需要）
- 历史：随模块拆分形成；`f572e8cc` 明确锁序
- 归属：**A**

#### [AK-L03] 盘/会话句柄表 bucket 锁
- 位置：`windows/AppKernel/src/disk/handle/handle.c`、`session/session_handle.c`
- 等待形态：`AcquireSRWLockShared/Exclusive(bucket->Lock)`
- 下游：所有公开入口的 `LookupPin`、`HandleCreate`、`RetireEntry`
- 上游：bucket 锁只包住查表/摘链；持有者不调用任何可能阻塞的函数
- 上游是否干净：**是**。`AkDiskLookupPin` 拿到 pin 后立即放锁；retire 先放 bucket 再摘会话链表
- 当前兜底：不需要
- 历史：2026-12-06 工作区新增；设计见 AK_DISK/AK_SESSION 文档
- 归属：**A**

#### [AK-L04] PinLock + PinDrainCondition
- 位置：`windows/AppKernel/src/session/session_handle.c`
- 等待形态：`AcquireSRWLockExclusive(PinLock)` + `SleepConditionVariableSRW`
- 下游：`AkSessionReleaseEntry`/`RetireEntry`/`WaitForFinalRef`
- 上游：引用计数递减者；最后一次递减 `WakeAllConditionVariable`
- 上游是否干净：**是**；`PinLock` 是叶子锁，内部不再取其他锁
- 当前兜底：无预算/探针（同 AK-05）
- 历史：2026-12-06 工作区新增
- 归属：**A**

### 2.3 KMDF 等待

#### [KM-01] 非 owner 关闭等待 CloseDoneEvent
- 位置：`windows/YumeDiskKMDF/YumeDiskKMDF/session/session.c`，`ControlSessionClose`
- 等待形态：`KeWaitForSingleObject(CloseDoneEvent, ...)`
- 下游：后到的 `ControlSessionClose` 调用者（watchdog / EvtFileCleanup 竞争）
- 上游：close owner `ControlSessionCloseOwner` 最后 `KeSetEvent(CloseDoneEvent)`
- 上游是否干净：**是（条件性同 KMDF-02/03/04/05）**。owner 自己的等待都有 debug 预算/release 无界，且 SCSI sweep 是同步 sweep
- 当前兜底：debug 5 秒后返回（不 bugcheck，因为 owner 自己的阶段会记录）；release 无界
- 历史：`e9b9950d` 统一 close 选举；`83c9ab0a` 改成 debug/release 分流
- 归属：**A**；需要探针看到 OwnerWait 阶段

#### [KM-02] InFlightRequestCount 排空
- 位置：`session/session.c`，`ControlSessionDrainInFlightIo` / `ControlSessionDrainCounter`
- 等待形态：`KeWaitForSingleObject(InFlightZeroEvent)`（debug 1 秒 / release 无界）
- 下游：close owner
- 上游：每个控制请求完成时 `ControlSessionRelease` 在计数归零时 `KeSetEvent`；slot 请求还要求 SCSI cleanup 完成后回调 `WdfRequestCompleteWithInformation`
- 上游是否干净：**是**。close owner 先发 cleanup，SCSI `DiskHandleRemoveAllDisks` 完成 pending/队列，KMDF 完成回调递减计数
- 当前兜底：debug 1 秒 `CtrlCloseFaultResidual/InFlightDrain` bugcheck；release 无界；`CTRL_CLOSE_FAULT` 快照
- 历史：`e8766309` 引入 owner 计数；`83c9ab0a` 加 debug 检查；`32adc277` 加 cleanup BUSY 重试
- 归属：**A**

#### [KM-03] PendingSlotCount 排空
- 位置：`session/session.c`，`ControlSessionDrainPendingSlots`
- 等待形态：`KeWaitForSingleObject(PendingSlotZeroEvent)`（debug 1 秒 / release 无界）
- 下游：close owner
- 上游：`ControlSessionReleaseSlot`（`ControlCompleteAsyncSlotRequest` 或错误路径）递减并 signal
- 上游是否干净：**是**。slot owner 由 SCSI sweep 或完成回调结清；未结清时 debug 快照 bugcheck
- 当前兜底：debug 1 秒 `CtrlCloseFaultResidual/SlotDrain`；release 无界
- 历史：`e8766309` / `83c9ab0a`
- 归属：**A**

#### [KM-04] 关闭清扫 BUSY 重试
- 位置：`windows/YumeDiskKMDF/YumeDiskKMDF/session/session.c`，`ControlSendSessionCleanup`
- 等待形态：`ControlSendSessionCleanupBounded` + `KeDelayExecutionThread(10ms)` 重试
- 下游：close owner
- 上游：SCSI `DiskHandleRemoveAllDisks` 的 all-or-nothing target 栅栏；返回 BUSY 时栅栏被 CreateDisk/RemoveDisk/PnP 持有
- 上游是否干净：**是**。栅栏持有者都是有限步路径；SCSI 不做外部等待
- 当前兜底：debug 5 秒预算（`CTRL_SESSION_CLOSE_BUDGET_MS`），超时 `CtrlCloseFaultTimeout/CleanupSend` bugcheck；release 无界
- 历史：`32adc277` 引入 BUSY 重试；`83c9ab0a` 删除 abandon、改为 debug fail-fast/release 无界
- 归属：**A**

#### [KM-05] 清扫 IRP 的完成等待
- 位置：`windows/YumeDiskKMDF/YumeDiskKMDF/transport/miniport/miniport.c`，`ControlSendSessionCleanupBounded`
- 等待形态：`IoCallDriver` + `KeWaitForSingleObject(DoneEvent, ...)`
- 下游：close owner
- 上游：SCSI `DiskHandleRemoveAllDisks` 同步完成 SRB；I/O manager 在 IRP 完成时写 `IoStatus`、signal event
- 上游是否干净：**是**（SCSI sweep 不等待外部 I/O，`close-invariants.md` I7）
- 当前兜底：debug 5 秒 / release 无界；超时路径故意不释放 `message`（挂起 IRP 仍可能写）
- 历史：`76e5e511` 引入有界清扫消息；`83c9ab0a` 加 `CTRL_WAIT_INFINITE_MS`/fail-fast
- 归属：**A**

#### [KM-06] transport runtime ActiveCount 排空
- 位置：`windows/YumeDiskKMDF/YumeDiskKMDF/transport/runtime.c`，`ControlTransportRuntimeDrainActive` / `ControlTransportRuntimeStop`
- 等待形态：`KeWaitForSingleObject(ActiveZeroEvent)`（debug 1 秒 / release 无界）
- 下游：close owner（`ControlTransportRuntimeStop`）
- 上游：每个 slot/sync command buffer 的 `ControlTransportRuntimeDereferenceActive`；sweep 完成后 slot 释放；同步命令在自身超时（3600s）或完成后释放
- 上游是否干净：**条件性**。slot 路径由 cleanup 保证；同步命令依赖 `ControlSendPreparedMiniportBuffer` 的 1 小时超时或 SCSI 返回。见 **KM-11**
- 当前兜底：debug 1 秒 `CtrlCloseFaultTimeout/RuntimeStop`；release 无界
- 历史：`e8766309` / `83c9ab0a`
- 归属：**A**（正常路径），异常组合见 KM-11 / B

#### [KM-07] 同步 miniport 命令等待
- 位置：`miniport.c`，`ControlSendPreparedMiniportBuffer` / `ControlSendMiniportBuffer` / `ControlProxyCommand`
- 等待形态：`ZwDeviceIoControlFile` + `ZwWaitForSingleObject(EventHandle, TimeoutMs)`
- 下游：控制面（CreateDisk/RemoveDisk/Notify/RemoveAll/Detach/Probe）
- 上游：SCSI miniport 完成 `IOCTL_SCSI_MINIPORT`；存储栈
- 上游是否干净：**否（外部）**。超时是 `CTRL_MINIPORT_SEND_TIMEOUT_MS = YUMEDISK_MINIPORT_TIMEOUT_SEC * 1000 = 3600 秒`，实际相当于无超时。close 路径会传入 debug 1 秒/release 无界
- 当前兜底：非关闭路径 1 小时超时；关闭路径由调用方的 `TimeoutMs` 决定；超时后 buffer/statusBlock 故意不释放（IRP 可能仍写）
- 历史：`0ec77517` 建立 transport runtime；`e8766309` 池化 IOSB；`83c9ab0a` 加无限等待支持
- 归属：**C**。必须在文档中明确“1 小时是外部存储栈的失败边界，不是收敛保证”

#### [KM-08] miniport 探测/打开同步发送
- 位置：`miniport.c`，`ControlProbeMiniportHandle` / `ControlOpenMiniportHandle`
- 等待形态：`ControlSendMiniportBuffer`（3600 秒）+ `ZwCreateFile`
- 下游：`ControlSessionTryOpen`
- 上游：SCSI miniport 的 QueryScsiInfo response
- 上游是否干净：**否（外部）**；但 probe 有 1 小时超时，打开失败会返回
- 当前兜底：显式超时；`ControlSessionTryOpen` 失败路径会清理
- 历史：同 KM-07
- 归属：**C**

#### [KM-09] 关闭故障快照后的 release 永久阻塞
- 位置：`windows/YumeDiskKMDF/YumeDiskKMDF/session/close/fault.c`，`ControlCloseFaultRecord`
- 等待形态：release 构建建一个永不 signal 的 `KEVENT` 并 `KeWaitForSingleObject(..., NULL)`
- 下游：关闭线程
- 上游：无。设计上不再返回
- 上游是否干净：**否（有意）**
- 当前兜底：debug 构建 `KeBugCheckEx(0xE2, 'YDCF', ...)`；release 硬挂
- 历史：`83c9ab0a` 删除 abandon，改为 debug fail-fast/release 硬挂；`close-invariants.md` I8/I9
- 归属：**D**。契约已写在 `close-invariants.md` §4.2；注意 `CtrlCloseStageOwnerWait` 目前没有实际使用

#### [KM-10] SessionLock 持锁跨同步 detach（B）
- 位置：`session/session.c`，`ControlSessionTryOpen` 的 `ControlTransportRuntimeStart` 失败分支和 `ControlAttachMiniportEndpoint` 失败分支
- 等待形态：`WdfWaitLockAcquire(fileContext->SessionLock, NULL)` 后调用 `ControlCloseMiniportHandle`（内部同步 detach，release 无界）
- 下游：open 失败线程
- 上游：SCSI `DiskHandleDetachControl` 返回；miniport 完成 IOCTL
- 上游是否干净：**否**。miniport 不应答时 `ControlCloseMiniportHandle` 在 release 下永久等待；同一把 `SessionLock` 是 `ControlEvtSessionWatchdogTimer` / `ControlSessionHeartbeat` 的入口，watchdog 无法选举 close owner
- 当前兜底：debu g 1 秒 detach 预算 + bugcheck；release 无界。该路径没有单独的探针/日志阶段
- 历史：`e9b9950d` 引入统一 close；`83c9ab0a` 把 abandon 换成 `ControlCloseMiniportHandle` 同步路径；之后一直存在
- 归属：**B**（确定缺陷）。修法：在持 `SessionLock` 前完成 detach，或把 detach 改成异步/可取消，并给 open 失败路径单独预算

#### [KM-11] 同步命令超时与关闭 1 秒预算不一致（条件性 B）
- 位置：`runtime.c` 的 `ControlTransportRuntimeDrainActive` / `ControlTransportRuntimeStop`，与 `miniport.c` 的 `CTRL_MINIPORT_SEND_TIMEOUT_MS`
- 等待形态：`ActiveZeroEvent` 等待
- 下游：close owner
- 上游：一个正在执行的同步控制命令（`ControlTransportRuntimeAcquireSyncCommandBuffer` 持有 Active 引用），它可能在 `ControlSendPreparedMiniportBuffer` 里等最多 3600 秒
- 上游是否干净：**否（条件性）**。debug close 的 1 秒检测窗口会比上游的合法超时更短；若 close 开始时正好有一个慢同步命令在飞，debug 会以 `RuntimeStop` bugcheck，release 会等近 1 小时
- 当前兜底：debug 1 秒 / release 无界；`CTRL_CLOSE_FAULT` 快照
- 历史：`83c9ab0a` 引入 1 秒阶段窗口；`e8766309` 引入 sync pool
- 归属：**B**（条件性）。修法：给 sync pool 的活动请求也建立“cleanup 后必须很快返回”的保证，或在 close 时取消/放弃该命令；不能仅把 debug 窗口放大

### 2.4 KMDF 锁等待

#### [KM-L01] SessionLock 获取（含 KM-10）
- 位置：`session/session.c`，`ControlSessionAcquire`、`ControlSessionAcquireSlot`、`ControlSessionHeartbeat`、`ControlEvtSessionWatchdogTimer`、`ControlSessionTryOpen`
- 等待形态：`WdfWaitLockAcquire(SessionLock, NULL)`（无限）
- 下游：控制 IOCTL、心跳、watchdog
- 上游：持锁者。正常持锁只做状态检查/引用计数，短；异常路径见 KM-10
- 上游是否干净：**否（条件性）**；正常路径干净，open 失败路径跨同步 detach
- 当前兜底：无锁等待探针
- 历史：`120c6f42` watchdog/`e9b9950d` 统一 close
- 归属：**B**（因 KM-10）

#### [KM-L02] 其余 KMDF 自旋锁
- 位置：`OpenLock`（`ControlSessionInitialize`/`ControlSessionTryOpen`/`ControlSessionReleaseDeviceOpen`）、`PendingEventSlotLock`（`ControlTryReservePendingEventSlot`/`ClearPendingEventSlot`）、`runtime->FreeListLock`/`SyncFreeListLock`/`ActiveListLock`、`FriendlyNameLock`
- 等待形态：`WdfSpinLockAcquire`
- 下游：控制面/设备清理
- 上游：持锁者只改链表/计数/指针，不在锁内等待或调用完成回调
- 上游是否干净：**是**
- 当前兜底：不需要
- 历史：随各组件引入
- 归属：**A**

### 2.5 SCSI 等待

#### [SC-01] 媒体 worker 事件循环
- 位置：`windows/YumeDiskSCSI/YumeDiskSCSI/media/worker.c`，`DiskMediaWorkerThread`
- 等待形态：`KeWaitForSingleObject(&worker->Event, ..., NULL)`（无限）
- 下游：媒体 worker
- 上游：`DiskMediaTryServe` 的 `KeSetEvent`；`DiskShutdownMediaWorker` 置 Stop 后 `KeSetEvent`
- 上游是否干净：**是**。停止标志在 wait 前/后都复查；停机先设 Stop 再 signal
- 当前兜底：无预算/探针；停机 join 见 SC-03
- 历史：`1566b4a7` 引入 passive media worker；`fc58073d` 补足 stop/reset/ack 所有权
- 归属：**A**

#### [SC-02] 媒体 worker 建线程 work item 收尾
- 位置：`media/worker.c`，`DiskShutdownMediaWorker` 的 `while (State == CREATING) KeWaitForSingleObject(StartEvent)`
- 等待形态：`KeWaitForSingleObject(StartEvent, ..., NULL)`
- 下游：adapter 卸载
- 上游：`DiskMediaWorkerStartRoutine` 无论建线程成功/失败都 `KeSetEvent(StartEvent)` 并把 State 改成 READY/NONE
- 上游是否干净：**是**
- 当前兜底：无预算；work item 是 CriticalWorkQueue，正常必跑
- 历史：`1566b4a7`；`fc58073d`
- 归属：**A**

#### [SC-03] 媒体 worker 线程 join
- 位置：`media/worker.c`，`DiskShutdownMediaWorker` 的 `KeWaitForSingleObject(worker->ThreadObject, ..., NULL)`
- 等待形态：线程 join（无限）
- 下游：`DiskFreeAdapterResources`
- 上游：`DiskMediaWorkerThread` 退出。Stop 置位 + Event signal 后，若线程正在 `DiskPrepareMediaStaging` 的 `MmProbeAndLockPages`，要等缺页/远端介质返回
- 上游是否干净：**否（外部）**。远端介质/网络文件缺页可能长期不返回；没有 debug 预算或阶段探针
- 当前兜底：无
- 历史：`1566b4a7`；`91138f0e` 增加系统映射/锁页路径
- 归属：**C**（外部介质），是 X-6 的一端

#### [SC-04] 建媒体线程失败时的线程退出等待
- 位置：`media/worker.c`，`DiskCreateMediaWorker` 的 `ObReferenceObjectByHandle` 失败分支
- 等待形态：`ZwWaitForSingleObject(ThreadHandle, FALSE, NULL)`
- 下游：`DiskMediaWorkerStartRoutine`
- 上游：刚创建的 `DiskMediaWorkerThread`；已 `Stop=1` + `KeSetEvent`
- 上游是否干净：**是**。线程尚未处理请求，会立即看到 Stop 退出
- 当前兜底：无
- 历史：`1566b4a7`
- 归属：**A**

#### [SC-05] flush worker 事件循环
- 位置：`queue/lifecycle/flush/runner.c`，`DiskFlushThread`
- 等待形态：`KeWaitForSingleObject(&extension->FlushEvent, ..., NULL)`
- 下游：flush worker
- 上游：`DiskQueueFlushSrb`/`DiskQueueAdoptEjectSrb`/`DiskQueueDirectAckBarrierSrb` 的 `KeSetEvent`；`DiskShutdownFlushWorker` 置 Stop 后 signal
- 上游是否干净：**是**
- 当前兜底：无预算/探针
- 历史：`9f96c293` 引入 flush 等待 app ack；`04de8a90` 收敛；`ae0281c6` 处理第四轮审计
- 归属：**A**

#### [SC-06] flush worker 线程 join
- 位置：`flush/runner.c`，`DiskShutdownFlushWorker`
- 等待形态：`KeWaitForSingleObject(FlushThreadObject, ..., NULL)`
- 下游：adapter 卸载
- 上游：flush worker 退出。它内部的 `DiskWaitDirectAckCopiesIdle`（5s）、`DiskWaitFlushDrained`（30s/5s）、`DiskWaitStopAck`（3s）都有界；停机置 `FlushStop` 后，`DiskWaitFlushDrained` 的下一轮检查会提前返回 FALSE，只有已经在进行的 StopPending 等待仍可能用满 3 秒
- 上游是否干净：**是**；停机通常不超过一次 StopAck（3 秒），正常 flush 单条最长 30 秒
- 当前兜底：无总预算/探针；shutdown 的 FlushStop 提前打断 drain
- 历史：`9f96c293` / `04de8a90` / `ae0281c6`
- 归属：**A**（有界等待，但多请求排队时总时长仍取决于队列长度，应补 debug 阶段）

#### [SC-07] DIRECT ACK 拷贝屏障轮询
- 位置：`queue/lifecycle/direct_copy/barrier.c`，`DiskWaitDirectAckCopiesIdle`
- 等待形态：`KeDelayExecutionThread(1ms)` 轮询，deadline 5 秒
- 下游：reset/abort 的 flush worker
- 上游：DIRECT ACK 的锁外拷贝，运行在提交 ACK 的宿主/worker 线程；完成后 `DiskDirectCopyPendingFor` 变假
- 上游是否干净：**否（外部线程）**；有界 5 秒，超时按 reset 失败完成
- 当前兜底：`YUME_DIRECT_ACK_COPY_TIMEOUT_MS = 5000`
- 历史：`04de8a90` 引入；`fc58073d` 补所有权
- 归属：**C**

#### [SC-08] flush 排空轮询
- 位置：`queue/lifecycle/flush/drain.c`，`DiskWaitFlushDrained`
- 等待形态：`KeDelayExecutionThread(1ms)` 轮询，`TimeoutMs` = 30000（普通 flush）/ 5000（弹出）
- 下游：flush worker / 弹出 SRB
- 上游：AppKernel 写 worker 的 ACK 让 `PendingWrites`/`Media.Queue` 水位排空
- 上游是否干净：**否（宿主/App 依赖）**；有界超时，失败按 flush/eject 失败完成
- 当前兜底：`YUME_FLUSH_TIMEOUT_MS = 30000`、`YUME_STOP_DRAIN_TIMEOUT_MS = 5000`
- 历史：`9f96c293`；`04de8a90`；`ae0281c6`
- 归属：**C**

#### [SC-09] StopPending 的 AdoptStagingAck 等待
- 位置：`queue/lifecycle/flush/stop.c`，`DiskWaitStopAck`
- 等待形态：`KeWaitForSingleObject(AdoptAckEvent, 3 秒)`
- 下游：弹出 SRB（flush worker）
- 上游：宿主 `AkReportStagingAdopted` → AppKernel → KMDF → SCSI `DiskHandleAdoptStagingAck` 置事件；attempt 必须匹配
- 上游是否干净：**否（宿主依赖）**；3 秒超时后按失败完成
- 当前兜底：`YUME_STOP_ACK_TIMEOUT_MS = 3000`；`StopAckWaiting`/`StopAttempt` 防迟到 ack
- 历史：`ab3913d0` 窄化 STOP 握手；`956a638f` 携带 attempt；`ae0281c6`
- 归属：**C**（X-5 的环只由这个超时打破）

#### [SC-10] 存储视图释放 work item 收尾
- 位置：`core/protocol.c`，`DiskShutdownTargetStorage` 的 `while (Queued != 0) KeWaitForSingleObject(StorageReleaseEvent)`
- 等待形态：`KeWaitForSingleObject(..., NULL)`
- 下游：adapter 卸载
- 上游：`DiskStorageReleaseWorkRoutine` 在锁内把 `StorageReleaseQueued` 清零并 `KeSetEvent`；signal/clear 同锁，避免丢唤醒
- 上游是否干净：**是**。work item 由 `ExQueueWorkItem(CriticalWorkQueue)` 排队；`Shutdown` 后新视图不再排队、由本路径同步排空
- 当前兜底：无预算；正常必跑
- 历史：`d27ffcd6` 改为 IRQL-safe 的异步 view 释放 + PASSIVE 排空
- 归属：**A**

#### [SC-11] 媒体 rundown 排空
- 位置：`core/protocol.c`，`DiskReleaseDetachedStorage` 的 `ExWaitForRundownProtectionRelease(&Disk->MediaRundown)`
- 等待形态：rundown 引用排空（无期限）
- 下游：PASSIVE 的视图释放 work item / adapter 卸载
- 上游：所有 `ExAcquireRundownProtection` 的 direct media 请求；`DiskMediaCompleteRequest` 在完成时 `ExReleaseRundownProtection`
- 上游是否干净：**否（外部介质）**。direct 请求的完成依赖媒体 worker 的锁页/拷贝；远端介质缺页可长期阻塞
- 当前兜底：无预算/探针
- 历史：`91138f0e` 引入 dense memory 直读；`1566b4a7` 媒体 worker 负责拷贝
- 归属：**C**（X-6 的另一端）

#### [SC-12] Media.CopyLock 自旋等待
- 位置：`media/worker.c` 的 `DiskCopyMediaStagingLocked` / `DiskCancelQueuedMediaRequests`
- 等待形态：`KeAcquireSpinLock(&worker->CopyLock)` 自旋
- 下游：reset/abort 的扫描线程
- 上游：worker 在 CopyLock 内做一次已锁页的 `RtlCopyMemory`，最长一个 direct 请求（≤ `YUMEDISK_MEDIA_DIRECT_MAX_BYTES`）
- 上游是否干净：**是**。锁内不阻塞、不缺页、不调用外部；拷贝长度有界
- 当前兜底：不需要
- 历史：`1566b4a7`；`fc58073d`
- 归属：**A**（有界自旋，但 1MB 拷贝在 DISPATCH 下的自旋仍有毫秒级延迟，值得在文档中注明）

### 2.6 SCSI 锁等待

#### [SC-L01] InstanceLock → 读/写/事件队列锁链
- 位置：`queue/lifecycle/target/state.c` 的 `DiskResetQueueTargetStateLocked`、`pending.c` 的 `DiskCompleteTargetPendingInternal`、`write/ack/settle.c`、`write/batch/fill.c`
- 等待形态：`KeAcquireSpinLock` 嵌套
- 下游：CreateDisk/RemoveDisk/RemoveAll/reset/ACK 结算
- 上游：所有路径遵守 `InstanceLock -> ReadQueueLock/WriteQueueLock/EventSlot.Lock`；锁内只摘链/置状态/计数，完成 SRB 在锁外
- 上游是否干净：**是**。`DiskCompleteTargetPendingInternal` 在释放 InstanceLock 后才调用 `DiskCompleteReadRequest`/`DiskCompleteWriteRequest`/`DiskCompleteSlot`
- 当前兜底：debug 有 `DiskCheckSweepResidualLocked` 残留检查（`'YDCS'` bugcheck）
- 历史：`32adc277` 整理生命周期栅栏与 sweep；`83c9ab0a` 加 debug sweep 审计
- 归属：**A**

#### [SC-L02] EventSlot/Flush/Buffer/PendingMedia/ControlEndpoint/Session 锁
- 位置：`queue/event/event.c`、`queue/lifecycle/flush/*`、`core/protocol.c`、`control/control.c`
- 等待形态：`KeAcquireSpinLock`
- 下游：事件投递、flush 排队、视图 detach、控制端点、会话号
- 上游：短临界区；`KeSetEvent`/`KeClearEvent` 可在自旋锁内
- 上游是否干净：**是**
- 当前兜底：不需要
- 历史：随组件引入
- 归属：**A**

#### [SC-L03] CopyLock 自旋等待（同 SC-12）
- 位置：`media/worker.c`
- 等待形态：`KeAcquireSpinLock`
- 下游：reset/abort；worker 拷贝
- 上游：一次有界 memcpy
- 上游是否干净：**是**
- 当前兜底：不需要
- 历史：`1566b4a7`
- 归属：**A**

#### [SC-L04] per-target LifecycleBusy 栅栏
- 位置：`core/protocol.c` 的 `DiskTryAcquireTargetLifecycle` / `DiskTryAcquireAllTargetLifecycles`
- 等待形态：`InterlockedCompareExchange` **非阻塞**；拿不到返回 `STATUS_DEVICE_BUSY`
- 下游：CreateDisk/RemoveDisk/RemoveAll/系统 PnP 移除
- 上游：持栅栏的入口在有限步内释放
- 上游是否干净：**是**；等待由调用方（AK-06 / KM-04）重试
- 当前兜底：KMDF cleanup BUSY 重试 5 秒 debug/release 无界；AppKernel remove 重试无上限
- 历史：`32adc277` 引入
- 归属：**A**（栅栏本身不阻塞；重试等待归 AK-06/AK-07/KM-04）

### 2.7 补充的 B 类条目

#### [AK-18] 建盘持共享门跨同步 CREATE_DISK（条件性 B）
- 位置：`windows/AppKernel/src/disk/lifecycle/lifecycle.c` 的 `AkDiskCreate`
- 等待形态：`AcquireSRWLockShared(LifecycleLock)` 覆盖 `AkProtocolCreateDisk` 与 worker 启动
- 下游：create 线程；同时任何 close/RemoveAll 在等独占门
- 上游：SCSI `DiskHandleCreateDisk`（`MmMapViewInSystemSpace`、`DiskStartMediaWorker`、`DiskBeginTargetInstance`）
- 上游是否干净：**条件性**。`MmMapViewInSystemSpace` 对远端/慢介质可能阻塞；create 没有 WaitStage，close 等门时 `AkQueryDiskWaitState` 通常显示 `Idle`
- 当前兜底：无阶段探针、无 debug 预算
- 历史：create 一直是同步路径；`f572e8cc` 给 remove/teardown 加探针时没有覆盖 create；`32adc277` 让 RemoveAll 与 create 线性化后这个门等待才变得显著
- 归属：**B**（条件性）。至少补 `CreateGate`/`CreateCommand` 阶段探针与 debug 预算

#### [AK-19] REMOVE_DISK 的 DELETE_PENDING 退出依赖心跳（条件性 B）
- 位置：`lifecycle.c` 的 `AkDiskRemoveStatusIsRetryable` 与 `AkSessionIsTransportAvailable`
- 等待形态：重试循环（同 AK-06）
- 下游：remove 线程，且持有 `LifecycleLock` 共享
- 上游：KMDF watchdog/外部 file cleanup 置 `ControlEndpointClosing` 后 SCSI 对所有生命周期命令返回 `DELETE_PENDING`；AppKernel 侧的退出依赖心跳失败把 `TransportReady` 置 FALSE，或 KMDF 最终关闭控制句柄后 IOCTL 返回失败
- 上游是否干净：**否（条件性）**。如果心跳线程被 AK-04/X-7/X-8 卡住，remove 只能等控制句柄关闭；而 KMDF close owner 又在等这个 remove 的 in-flight 计数归零，两个方向互相拖延
- 当前兜底：`AkDiskWaitStageRemoveDiskRetry` 只能看到“在重试”，看不到“为什么退不出”
- 历史：`32adc277` 把 DELETE_PENDING 列为可重试；`f572e8cc` 保留；没有与 watchdog close 的联合测试
- 归属：**B**（条件性）。修法：让 remove 定期复查 KMDF 会话状态的明确关闭信号，或让心跳失败成为可等待/可探针的条件，而不是唯一出口

---

## 3. 按归属分组的行动计划

### 3.1 A 类：补 debug 预算 + YDDR 探针

优先级从高到低：

1. **会话级探针（最大盲区）**
   - 位置：`AkSessionClose`、`AkSessionRemoveAllDisksObject`、`AkSessionStopHeartbeat`、`AkSessionWaitForFinalRef`
   - 需要阶段：`SessionCloseLookup`、`HeartbeatJoin`、`RemoveAllRetry`、`Sweep`、`SessionRetire`、`PinDrain`
   - 方案：新增 `AK_SESSION_WAIT_STAGE` + `AkQuerySessionWaitState`（AK_SESSION 文档 D11 方案 A），或先把阶段写进日志并让 YDDR 采样日志；BackendRust 的 `appkernel-disk-wait` probe 增加会话维度
   - 覆盖：AK-05、AK-07、KM-01 的 OwnerWait、X-3

2. **门等待探针**
   - 位置：`LifecycleLock` 的 `AcquireSRWLockShared/Exclusive` 前后
   - 需要字段：`GateWaitStage`、`GateHolder`（create/remove/close/sweep）、`GateWaitStartTick`
   - 覆盖：AK-L01、AK-18、X-2

3. **同步控制命令探针**
   - 位置：`AkProtocolSendMessage` / `AkProtocolSendShortCommand` 外层
   - 需要字段：命令号、target、session、开始 tick；只对非 slot 命令
   - 覆盖：AK-10、AK-04、AK-18

4. **KMDF 关闭探针**
   - 现状：`CTRL_CLOSE_FAULT` 只在失败时记录；没有“当前阶段”可查询
   - 需要：在 `FileContext` 里维护 `CloseStage`/`CloseStageTick`（OwnerWait/CleanupSend/InFlightDrain/SlotDrain/RuntimeStop/Detach），由 YDDR 采样或日志导出
   - 覆盖：KM-01、KM-02、KM-03、KM-04、KM-05、KM-06

5. **SCSI 卸载/媒体探针**
   - 位置：`DiskShutdownMediaWorker`、`DiskReleaseDetachedStorage`、`DiskShutdownFlushWorker`
   - 需要：阶段（StartEventWait/ThreadJoin/RundownWait/CopyLock）+ target + tick
   - 覆盖：SC-02、SC-03、SC-06、SC-10、SC-11、X-6

6. **已有探针但缺 debug 预算的 A 类**
   - AK-06 `RemoveDiskRetry`：debug 加“重试次数 + 总时长”上限与 `DebugBreak`（release 保持无界）
   - AK-07 `RemoveAllRetry`：同上
   - KM-05/ KM-04：已有 5 秒/1 秒 debug 预算，保持
   - SC-06：给 flush worker join 加 debug 总预算（38 秒是理论上限，debug 可更短并记录阶段）
   - SC-10：加 debug 预算，尽管 work item 正常情况下必跑

7. **文档化**
   - `AppKernel-SDK文档.md` §8.5 与 `docs/projects/driver/README.md` 已写“回调排空无期限”；补“`AkClose` 的 heartbeat join/REMOVE_ALL/pin 排空也可能无期限”的明确说明
   - `docs/projects/driver/testing.md` 增加“如何用 WaitStage + session probe + KMDF CloseStage 定位”的步骤

### 3.2 B 类：先修上游

| 编号 | 要修的上游行为 | 最小改动 | 验收 |
| --- | --- | --- | --- |
| AK-04 / X-8 | KMDF 控制队列不可取消，AppKernel 心跳同步发送无法被 `CancelSynchronousIo` 打断 | 在 `ControlEvtIoDeviceControl` 对长命令 `WdfRequestMarkCancelable` + `EvtIoCanceledOnQueue`；或让心跳发送改成 async + 可取消等待；`AkSessionStopHeartbeat` 增加 debug 预算/断点 + 阶段探针 | 让 SCSI 故意挂起一个 heartbeat，验证 close 在 debug 下报阶段、release 不再无限等待 |
| KM-10 / X-7 | `ControlSessionTryOpen` 持 `SessionLock` 调同步 detach | 把 `ControlCloseMiniportHandle` 移到 `WdfWaitLockRelease` 之后；detach 失败只记录，不再持锁等待；给 open 失败路径单独的 debug 预算 | 注入 miniport 不响应，确认 watchdog 仍能拿到 `SessionLock` 并选举 close |
| AK-19 / X-9 | `REMOVE_DISK` 的 `DELETE_PENDING` 退出依赖心跳置 broken 或控制句柄关闭 | 让 `AkSessionIsTransportAvailable` 同时检查 KMDF 明确关闭信号（例如查询 session state 的 `Closing/Closed`），或让 remove 在 `DELETE_PENDING` 持续 N 次后把 transport 视为不可用；补联合测试 | 并发 KMDF watchdog close 与 AppKernel remove，确认 remove 在有限步内退出或返回确定错误 |
| AK-18 | `AkDiskCreate` 持共享门跨同步 CREATE_DISK，没有阶段/预算 | 增加 create 阶段探针与 debug 预算；确认 `MmMapViewInSystemSpace` 失败/阻塞时 create 能收口 | 注入 section 映射失败/慢映射，确认 close 能拿到门或 debug 快照指向 create |
| KM-11 | close 的 1 秒 `RuntimeStop` 窗口短于同步命令 3600 秒超时 | 让 cleanup 后的 sync command 快速失败（check `ControlEndpointClosing`/`Runtime.State`），或给 sync pool 单独的关闭取消路径；不要把 debug 窗口单纯放大 | 在 close 开始时让一个 sync command 处于慢路径，确认 debug 不误报、release 不在 1 小时内挂住 |

### 3.3 C 类：显式超时/外部依赖标记

| 编号 | 位置 | 现超时/兜底 | 要求 |
| --- | --- | --- | --- |
| AK-10 | `AkProtocolSendMessage` | 无 | 保持数据面无超时；用探针暴露命令与阶段 |
| AK-11 | `AkProtocolOpenControlDevice` | 2 秒 | 已够，不改 |
| KM-07 | `ControlSendPreparedMiniportBuffer` | 3600 秒 | 在文档中写明“外部存储栈超时”；不要把它当收敛保证 |
| KM-08 | `ControlProbeMiniportHandle` | 3600 秒 | 同上 |
| SC-03 / SC-11 | media worker join / rundown | 无 | 补 debug 阶段快照；release 允许硬挂（属于介质故障） |
| SC-07 | `DiskWaitDirectAckCopiesIdle` | 5 秒 | 保持；失败按 reset 失败 |
| SC-08 | `DiskWaitFlushDrained` | 30 秒 / 5 秒 | 保持；失败按 flush/eject 失败 |
| SC-09 | `DiskWaitStopAck` | 3 秒 | 保持；这是 X-5 环的唯一破环点，不能删 |

### 3.4 D 类：写下契约

1. **AK-02 debug fatal**：`docs/projects/driver/README.md` 已写“debug 断点后不返回”；补一句“release 不编译该路径”。
2. **AK-03 / AK-15 宿主回调排空**：SDK §8.5 已禁止回调内长等待；补“归还类回调（`release_write_slot_buffer`/`release_write_targets`）也必须有限返回，否则拆盘/close 不返回”。
3. **KM-09 release 关闭故障**：`close-invariants.md` §4.2 已写 release 硬挂；补齐 `CtrlCloseStageOwnerWait` 的使用说明（当前枚举存在但未使用）。
4. **心跳 join**：如果决定保留 release 无界，必须在 `AppKernel-SDK文档.md` 的 `AkClose` 后置条件里明确“心跳线程的同步命令不可取消时，`AkClose` 不返回”；不能只写在内部注释。
5. **`AkClose` 的非 owner 语义**：头文件已写“并发 close 的其他调用者可能在实际销毁完成前返回”；补“这不能作为资源可释放的信号”，与 `docs/tmp/2026-12-06-aksession-handle-refactor.md` D3 一致。

---

## 4. 与 `docs/tmp/2026-12-06-akdisk-handle-refactor.md` 的交叉引用

| 本文条目 | AK_DISK 文档位置 | 关系 |
| --- | --- | --- |
| AK-05 / AK-07 / X-3 | §3.4-3.5、§5.2 | AK_DISK 文档只把 `LifecycleLock` 与 `Refs` 列为“待决策”；本文确认工作区已实现 `PinLock`/`PinDrainCondition`/`LifecycleLock`，并补“等待收束”视角 |
| AK-01 / AK-02 / AK-03 | §1.3 H4/H5、§4.2 第 6/7 条 | AK_DISK 文档的“worker join 回调闸门”清单；本文补历史（`d27ffcd6` → `32adc277` → `f572e8cc`）与归属 A/D |
| AK-06 | §1.3 D7、§2.2 | AK_DISK 文档关注 UAF；本文补 `DELETE_PENDING` 的活性出口（AK-19 / X-9） |
| AK-L01 | §3.4、§4.2 第 6 条 | 锁顺序一致；本文补“谁在等门”的探针缺口 |
| KM-02/03/05 | §3.8 错误语义表 | AK_DISK 文档只关心盘句柄；本文把 KMDF owner 计数等待单独列出 |
| SC-01..SC-12 | 不在 AK_DISK 范围内 | 本文新增；与 AK_DISK 文档 §3.5 的“sweep 看到完整对象”互为跨层前提 |
| X-6 / SC-11 | 不在 AK_DISK 范围内 | 媒体 rundown 不属于盘句柄，但对“`AkRemoveDisk` 返回后不再访问 disk_ctx”是外部前置条件 |

**冲突提示**：`docs/tmp/2026-12-06-akdisk-handle-refactor.md` §3.5 末尾仍写“`AkClose` 不得与盘 API 并发”；工作区已经用会话句柄 + `LifecycleLock` 放宽了这条。本文的等待分析以工作区实现与 `include/appkernel.h` 为准；该段应随 `2026-12-06-aksession-handle-refactor.md` 一起改写。

---

## 5. 审计边界与未覆盖项

1. 本文不覆盖 `windows/BackendRust` 的 media lease 等待（`wait_for_media_instance`、`wait_for_direct_write_targets`、`MEDIA_LEASE_WAIT`）和宿主侧 `AkWaitResponse` 消费者退出逻辑；这些属于用户态宿主，不是本次内核/驱动栈范围。
2. 本文不评估 SCSI 数据面队列的吞吐/公平性，只判断“是否存在阻塞入队/等待环”。结论是没有阻塞入队。
3. `windows/shared/yumedisk_proto.h` 只用于确认版本/超时常量；未审计协议版本兼容性。
4. 工作区处于中间状态：`session_handle.c`/`disk/handle.c` 的 pin/retire 代码与 `docs/tmp/2026-12-06-aksession-handle-refactor.md` 的描述可能还有差异；本文按函数契约描述，不按行号。接手时先以构建和该文档 §9 的“在飞改动清单”核对。
