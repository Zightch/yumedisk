# 无主代码清理（2026-12-06，仅两个驱动）

范围：`windows/YumeDiskKMDF/**`、`windows/YumeDiskSCSI/**`。
判据：删掉后不改变任何可观察行为，也不需要新机制接替。只处理五类无主代码；
OS 契约、产品语义分支、跨不可控边界的等待、已决定保留的去重、审计待修缺陷、
`#if DBG` 清扫残留断言一律不动。

方法：

1. 全仓（两个驱动目录内全部 `.c/.h`，排除 `.vs/`、`x64/`）按符号、字段名、宏名搜索；
2. 对每个命中行区分读/写、是否出现在判断里、是否只在定义它的模块里；
3. 只有"零读"（或唯一读点本身不可达）才删；证明不了的一律进存疑清单。

净行数：**删除 104 行，新增 0 行**（KMDF 88，SCSI 16）。

## 1. 分类汇总

| 类 | 条数 | 净行数 |
| --- | ---: | ---: |
| 1 死代码 | 4 组（含 2 个宏、1 个不可达分支、2 个无引用字段） | 25 |
| 2 触发条件已不存在的重试 | 0 | 0 |
| 3 只防"不可能事件"的标志 | 0 | 0 |
| 4 没人读的状态副本 | 9 组 | 67 |
| 5 重复记账 | 1 组（两个计数器） | 12 |
| 合计 | | 104 |

## 2. 第 1 类：死代码

### 2.1 `DRIVER_NAME`（KMDF、SCSI 各 1 行）

- 文件：`windows/YumeDiskKMDF/YumeDiskKMDF/core/defs.h:8`、`windows/YumeDiskSCSI/YumeDiskSCSI/core/defs.h:9`
- 删除：`#define DRIVER_NAME "..."`
- 证据：在两个驱动目录内搜索 `DRIVER_NAME`，只有定义本身；全仓 `windows/**` 的 `.c/.h/.inf/.vcxproj` 也没有任何引用。没有任何字符串拼接、日志或 INF 使用它。
- 净行数：2。

### 2.2 KMDF `CTRL_ASYNC_SLOT_REQUEST.SlotType` 的不可达完成分支

- 文件：`windows/YumeDiskKMDF/YumeDiskKMDF/transport/slot/slot.c:31-45`（改动前）；字段与赋值在 `transport/runtime.h:13`、`transport/runtime.c:127`、`slot.c:333,410,477`（改动前）
- 删除：`else if (AsyncRequest->SlotType == YumeDiskSlotTypeWrite) { ... }` 整段（15 行），以及字段声明、`ResetSlotRequest` 的清零和三个代理里的赋值（共 5 行）。
- 证据：
  - `ControlCompleteAsyncSlotRequest` 的分支顺序是 `Command == ReadBatch || Command == WriteBatch` → `Command == SubmitEventSlot` → `SlotType == Write` → `else`。
  - 全仓只有三个入口会给异步 slot 请求赋值 `SlotType`：`ControlProxyReadBatchAsync` 同时置 `Command = ReadBatch`、`SlotType = Read`；`ControlProxyWriteBatchAsync` 同时置 `Command = WriteBatch`、`SlotType = Write`；`ControlProxySubmitEventSlotAsync` 同时置 `Command = SubmitEventSlot`、`SlotType = Invalid`。
  - `ControlTransportRuntimeAcquireSlotRequest` 的调用点只有这三处。
  - 因此 `SlotType == Write` 必然已经在第一个分支被 `Command == WriteBatch` 截获，第三个分支永远走不到；它内部的槽头长度检查也从未执行过。分支删除后该字段不再有读取者，字段与写入一并删除。
- 净行数：20（分支 15 + 字段/清零/赋值 5）。

### 2.3 SCSI `YUME_WRITE_BATCH.Failed`

- 文件：`windows/YumeDiskSCSI/YumeDiskSCSI/core/defs.h:77`
- 删除：`BOOLEAN Failed;`
- 证据：全仓搜索 `Failed`，只有字段声明本身。`RtlZeroMemory(batch, sizeof(*batch))` 会把它清零，但没有任何写入点或读取点；失败状态实际走 `FinalStatus`/`DiskCompleteWriteBatch(Status)`。
- 净行数：1。

### 2.4 SCSI `YUME_JOB.Event`

- 文件：`windows/YumeDiskSCSI/YumeDiskSCSI/core/defs.h:408-409`
- 删除：字段及其上方注释 `/* 系统移除要交付的事件（YumeJobSystemRemove 用）。 */`
- 证据：全仓搜索 `Job->Event` / `job->Event` / `.Event =`，零命中；字段只被 `RtlZeroMemory(job, sizeof(*job))` 清零。系统移除事件实际在 `DiskSettleSystemRemove` 里以局部 `YUMEDISK_DISK_EVENT eventRecord` 构造，再交给 `DiskCompleteTargetPendingWithEvent`。
- 净行数：2。
- 备注：`defs.h` 上方"YumeJobSystemRemove 留给 PnP 接线……目前只有 kind 和 Event 字段，没有执行体和提交入口"的段落已同时过时（执行体和提交入口都存在）。按"不改注释解释删了什么"的要求，本轮未改这段文字。

## 3. 第 2 类：触发条件已不存在的重试

**0 条。**

证据：在两个驱动目录内搜索 `retry|retries|retried|resend|again`，只命中 `DiskFindAdapter` 的 OS 回调参数 `Again` 和几处注释；没有重试循环或重发分支。KMDF 关闭清扫对 `STATUS_DEVICE_BUSY` 的重发已在 `4dbf9852` 删除，当前 `ControlSessionCloseOwner` 只发一次并保留确定结果。其余 `for (;;)` 都是等待/排空循环（session drain、runtime drain、DIRECT ACK barrier、flush drain、worker 主循环），不是"因某返回码而重试"的代码。

## 4. 第 3 类：只防"不可能事件"的标志

**0 条。**

证据：代码里的去重标志只有两组：

- KMDF `ActiveToken` + `CompletionState` 三态完成认领（`ControlTryClaimAsyncSlotCompletion`）；
- SCSI `Signature` + `Completed`（`DiskCompleteReadRequest` / `DiskCompleteWriteRequest`）。

这两组是任务明确要求保留、尚未决定去留的，未动。`EjectPending`、`SystemConfirmed`、`DirectWritePause`、`PendingDataChangedUa`、`StopAttempt`/`AdoptAckStatus`、`PendingStopEvent`/`PendingTargetRemoved` 也都有真实消费者或属于审计待修缺陷，未动。`YUME_WRITE_REQUEST.CopyTracked`、`YUME_DISK.StorageReleaseQueued`、`YUME_MEDIA_WORKER.StartEvent/State`、`YUME_MEDIA_REQUEST.Started`、`YUME_WRITE_REQUEST.Queued` 等标志都参与实际判断或链表操作。除上述无引用字段外，没有找到"只为不可能事件而存在、且不在任何判断里"的标志。

## 5. 第 4 类：没人读的状态副本

### 5.1 KMDF `CTRL_INPUT_MESSAGE.BufferSize`

- 文件：`windows/YumeDiskKMDF/YumeDiskKMDF/control/ioctl.c:10,53`（改动前）
- 删除：字段 `size_t BufferSize;` 与赋值 `InputMessage->BufferSize = inputSize;`
- 证据：`CTRL_INPUT_MESSAGE` 只在本文件内使用；`BufferSize` 只有"声明 + 赋值"两处，没有任何读取。输入缓冲的边界由 `InputBufferLength`/`inputSize` 在 `ControlGetInputMessage` 内校验，`RequestLength` 才是后续转发使用的长度。
- 净行数：2。

### 5.2 KMDF `CTRL_ASYNC_SLOT_REQUEST.SlotId`

- 文件：`windows/YumeDiskKMDF/YumeDiskKMDF/transport/runtime.h:11`；`transport/runtime.c:125`；`transport/slot/slot.c:331,408,475`（改动前）
- 删除：字段、`ResetSlotRequest` 的清零、三个代理里的赋值。
- 证据：按成员访问搜索 `AsyncRequest->SlotId` / `SlotRequest->SlotId` / `asyncRequest->SlotId`，只有 1 次清零 + 3 次赋值，零读取。协议里的 `TxId`/`SlotId` 并没有通过这个字段回传：读写批用 `Header.TxId`，事件槽用函数参数 `SlotId` 直接写进 `YUMEDISK_SUBMIT_EVENT_SLOT`。
- 净行数：5（含字段声明 1、清零 1、赋值 3）。

### 5.3 KMDF `CTRL_TRANSPORT_RUNTIME.SessionContext`

- 文件：`windows/YumeDiskKMDF/YumeDiskKMDF/transport/runtime.c:35,387`（改动前）
- 删除：字段 `PCTRL_FILE_CONTEXT SessionContext;` 与 `runtime->SessionContext = Context;`
- 证据：全文件精确搜索 `runtime->SessionContext` / `Runtime->SessionContext`，只有 `ControlTransportRuntimeStart` 里的一次赋值，零读取。请求对象自己的 `CTRL_ASYNC_SLOT_REQUEST.SessionContext` 另有字段且被大量使用，与本字段无关。
- 净行数：2。

### 5.4 KMDF `PoolHighWater` / `SyncPoolHighWater`（含两个更新函数）

- 文件：`windows/YumeDiskKMDF/YumeDiskKMDF/transport/runtime.c`（改动前 44、47、76-114、532、661）
- 删除：两个字段、`ControlTransportRuntimeUpdateHighWater`、`ControlTransportRuntimeUpdateSyncHighWater`、两处调用。
- 证据：`PoolHighWater` 的全部 3 个命中都在 `ControlTransportRuntimeUpdateHighWater` 自己的 CAS 循环里（一次读初值、两次 CAS）；`SyncPoolHighWater` 同样。两个更新函数只被 acquire 路径各调用一次，调用结果不参与任何判断、日志、IOCTL 返回或调试输出。池的上限判断用的是 `PoolObjectCount`/`SyncPoolObjectCount`，与高水位无关。
- 净行数：46（字段 2 + 两个函数 42 + 调用 2）。

### 5.5 SCSI `YUME_READ_BATCH.ResultCapacity`

- 文件：`windows/YumeDiskSCSI/YumeDiskSCSI/core/defs.h:48`；`queue/read/batch.c:150`
- 删除：字段与赋值 `batch->ResultCapacity = request->Capacity;`
- 证据：`ResultCapacity` 只有两处赋值（读批、写批各一处）和两处声明，零读取。读批实际使用的容量是 `request->Capacity`（在 `DiskHandleReadBatchIoctl` 内做事件区/上限校验），批对象自己从不复查它。
- 净行数：2（本字段；与 5.6 合计 4）。

### 5.6 SCSI `YUME_WRITE_BATCH.ResultCapacity`

- 文件：`windows/YumeDiskSCSI/YumeDiskSCSI/core/defs.h:64`；`queue/write/batch/posted.c:144`
- 删除：字段与赋值。
- 证据：同上；写批的 `Capacity` 在 `DiskHandleWriteBatchIoctl` 提交时已用于 `YUMEDISK_WRITE_BATCH_SIZE` 上限校验，之后不再读。
- 净行数：2。

### 5.7 SCSI `YUME_WRITE_BATCH.GroupId`

- 文件：`windows/YumeDiskSCSI/YumeDiskSCSI/core/defs.h:74`；`queue/write/batch/posted.c:148`
- 删除：字段与赋值 `batch->GroupId = Request->GroupId;`
- 证据：`GroupId` 的判断只在读批选择里（`DiskSelectReadBatchLocked` 读 `YUME_READ_BATCH.GroupId`）。写批的 `GroupId` 只有这一处赋值，零读取；写槽选择按 `SlotCapacity` 和 `NextSlot`，不按组。
- 净行数：2。

### 5.8 SCSI `YUME_DISK.Size`

- 文件：`windows/YumeDiskSCSI/YumeDiskSCSI/core/defs.h:175`；`core/job.c:197`
- 删除：字段与赋值 `disk->Size = diskSize;`
- 证据：精确搜索 `disk->Size` / `Disk->Size`，只有建盘作业里的一次赋值，零读取。容量由 `SectorCount`（READ CAPACITY）和 `SectorSize` 表达；直写边界用 `MediaSize`/`MediaBase`；`diskSize` 局部变量仍用于映射大小和 `MediaSize`。
- 净行数：2。

### 5.9 SCSI `YUME_DISK_EVENT_SLOT_STATE.SlotId`

- 文件：`windows/YumeDiskSCSI/YumeDiskSCSI/core/defs.h:101`；`queue/event/event.c:23,314`；`queue/lifecycle/target/state.c:22`
- 删除：字段、两处置零、一处从 `slotDescriptor->SlotId` 的赋值。
- 证据：精确搜索 `EventSlot.SlotId`，只有 3 次写入，零读取。完成事件槽时使用的是 `KernelVa`/`Capacity` 和 owner 的 token/context/routine；`slotDescriptor->SlotId` 仍在入口做 `== 0` 校验并写进协议槽描述，与本状态字段无关。
- 净行数：4。

## 6. 第 5 类：重复记账

### 6.1 KMDF `PoolAcquireFailures` / `SyncPoolAcquireFailures`

- 文件：`windows/YumeDiskKMDF/YumeDiskKMDF/transport/runtime.c`（改动前 45、48、491、498、517、528、535、620、627、646、657、673）
- 删除：两个字段与全部 10 处 `InterlockedIncrement`。
- 证据：两个字段都只有自增，没有任何读取、比较、日志或返回路径。失败本身已经通过返回值（`STATUS_DELETE_PENDING` / `STATUS_DEVICE_BUSY` / 创建失败）向调用方表达；这两个计数器是同一事件的第二份记账，且从不进入任何判断。
- 净行数：12（字段 2 + 自增 10）。

## 7. 存疑但没删

1. **`ControlEvtFileClose` 空回调**（`control/file.c:28-34`）：WDF 会调用它，函数体只有 `UNREFERENCED_PARAMETER`。改成传 `NULL` 行为等价，但它是框架注册的 OS 回调面，不属于"没有任何调用者"；删除会改变 `WDF_FILEOBJECT_CONFIG` 的注册内容，未删。
2. **大量未使用参数**：`DiskFillQueryCapabilities(Extension)`、`DiskReleaseDetachedStorage(Extension)`、`DiskQueueDetachedStorage(Extension)`、`DiskHandleCreateDisk/RemoveDisk/RemoveAllDisks(DeviceExtension)`、`DiskTryReturnPendingDataChangedUa(TargetId/Opcode/Path)`、`DiskHandleRequestSense(TargetId)`、`DiskResetBus(PathId)`、KMDF 的 `ControlAddDevice(Driver)`、`ControlEvtFileCreate(Device)` 等。它们零读，但删除要改函数签名和全部调用点（属于重构），且 `Path`/`Opcode` 带有诊断意图；本轮不动。
3. **`YumeTargetAbandoned`**（`core/defs.h:165`）：全仓没有任何写入点，只有 `DiskIsRemoving` 的比较项和注释。它是"适配器停止/意外移除"预留的目标状态，且与任务明确保留的 `SystemConfirmed`/PnP 系统移除语义属于同一条路径；删掉一个状态表项超过"删无主代码"的范围，未删。
4. **`TargetId >= MaxTargets || !DiskIsUsableTargetId(TargetId)` 的重复边界**：`MaxTargets` 只在 `DiskInitializeAdapter` 赋为 `YUMEDISK_MAX_TARGETS`（255），因此 `>= MaxTargets` 已包含 `> 254`。但这属于参数校验（OS 契约），且两处表达的是不同契约（适配器容量 vs 协议可用 target），未删。
5. **`ControlSubmitSlotMessage` 的 `submit == NULL || token == 0ull` 提前收口**：按当前关闭顺序（先排空 in-flight 再 Stop runtime）。运行时该分支不可达，但删除会把一个确定的错误结果变成对空函数指针的调用；证明依赖跨函数顺序，未删。
6. **`ControlTransportRuntimeAcquireSlotRequest` 的 `MessageBufferSize <` 分支**：当前三个调用方都传 `ControlSlotMessageBufferSizeMax()`，池内槽永远足够大；删除会去掉一个缓冲区溢出保护，未删。
7. **`ControlCompleteAsyncSlotRequest` 末尾的 `else { Status = STATUS_INVALID_PARAMETER; }`**：在删除 SlotType 分支后，按当前生产者不变量也不可达；但它是未知命令的防御性默认值，不属于"前面的条件已经包含它"，未删。
8. **三个 `ControlProxy*Async` 内的重复校验**（`SlotCount/AckCount/TxId/Capacity`）：`ioctl.c` 入口已经校验过；这些函数是传输层自己的边界，仍可能被别的入口复用，且属于参数校验，未删。
9. **`ControlSessionTryOpen` 里第二次 `State = Invalid`**（`session/session.c` 改动前 370）：状态在 `CreateResources` 已经是 Invalid，正常情况下这次写入是冗余的；但无法在不依赖 WDF file-object 串行化证明的前提下排除并发 cleanup 观察，未删。
10. **`DiskCompleteJob` 末尾 `DiskFree(Job)`**（`core/job.c`）：SRB 作业有 `Srb`，系统移除作业有 `Done`，按当前两种作业该分支不可达；这是所有权兜底而不是标志，删除只会在不变量被破坏时泄漏内存，未删。
11. **`DiskHandleAttachControl` 要求 `MiniportContext/SubmitRoutine == 0`**：KMDF 恒填 0（缓冲先清零），目前恒真，但这是端点协议的形状校验，未删。
12. **`YUME_DISK_QUEUE_STATE.PendingReadCount`**：读取点只有 `state.c` 的 `#if DBG` 清扫残留断言。按任务要求保留测试/诊断断言，计数器本身因此仍有消费者，未删。
13. **`adapter.c` 的 `#pragma warning(disable: 4100/4189)`**：4100 掩盖了上面的未使用参数，4189 未定位到具体变量；删除 pragma 可能把现有代码变成 `/WX` 错误，未删。
14. **过时注释**：`core/defs.h` 的 `YumeJobSystemRemove` 段落仍提到已删除的 `Event` 字段且"没有执行体/提交入口"已不成立；`adapter.c:643` 的"实验开关"、`queue/read/batch.c:7` 的 "Diagnostic clock" 都没有对应代码。按"不改注释解释删了什么"的要求，本轮未改。

## 8. 构建验证

四条命令均为 `/W4 /WX`（从 `CL.command.1.tlog` 确认），`ApiValidator_Enable=false`：

| 工程 | 配置 | 结果 |
| --- | --- | --- |
| YumeDiskKMDF | Debug / Rebuild | 0 警告，0 错误 |
| YumeDiskKMDF | Release / Rebuild | 0 警告，0 错误 |
| YumeDiskSCSI | Debug / Rebuild | 0 警告，0 错误 |
| YumeDiskSCSI | Release / Rebuild | 0 警告，0 错误 |

## 9. 可能改变行为的条目（供逐条复核）

以下三条带条件逻辑或运行时状态，虽然证据都指向"不可达/零读"，仍单独列出：

1. **KMDF `SlotType == Write` 完成分支**（2.2）：如果未来出现第四个异步 slot 生产者，或某条路径只置 `SlotType = Write` 而不置 `Command = WriteBatch`，删除后该请求会落到 `else` 得到 `STATUS_INVALID_PARAMETER`，而不是按写槽头长度报完成信息。按当前三个生产者的成对赋值，这条路径不可达。
2. **KMDF 高水位更新函数**（5.4）：删除后 acquire 路径少了两次 CAS 循环。池对象数量、上限判断、返回值、完成顺序都不变；但如果有人在调试器/转储里依赖这两个字段观察池峰值，信息不再存在（代码内没有任何读取者）。
3. **KMDF `runtime->SessionContext`**（5.3）：删除的是 runtime 到会话的唯一反向指针。当前无读者；如果后续要加"从 runtime 反查会话"的诊断或回调，需要重新引入。

除此之外的删除对象都是从未进入任何判断的纯字段、纯赋值或纯自增；判断它们不改变可观察行为。
