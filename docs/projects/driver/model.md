# 驱动设计模型

本文是 `YumeDiskKMDF` / `YumeDiskSCSI` 当前实现（组件版本 `0.1.2.2`）的**唯一模型来源**：
三个平面、按盘的控制路径、独立模块、资源、等待、身份与状态。各模块文档和协议契约只引用
本文，不再各自重述。

契约字段与线格式见 `docs/protocols/driver-app/`；实现落在哪些目录见第 10 节。

## 1. 三个平面

驱动里所有逻辑仍落在三个平面上，它们只在固定位置交接：

| 平面 | 谁发起 | 谁完成 | 主干上只有一件事 |
| --- | --- | --- | --- |
| 控制面 | 应用 | 驱动 | 改变"有哪些盘、盘是什么状态" |
| 数据面 | 系统存储栈 | 应用或驱动自己的页视图 | 把字节搬进搬出介质 |
| 事件面 | 驱动 | 应用 | 告诉应用"系统要你做什么" |

主干上的所有权只在四个位置交接，每个位置只有一个归还动作：

| 交接点 | 谁交给谁 | 交的是什么 | 正常归还 |
| --- | --- | --- | --- |
| H1 子设备启动 | SCSI 子适配器 → KMDF 总线 | PDO/FDO、组件版本、启动状态 | 建盘事务结算 |
| H2 控制端点 | SCSI 子适配器 → KMDF（随启动上报），随后 KMDF → SCSI 调用 | 提交例程与 miniport 上下文；槽命令、同步控制命令 | 调用返回或完成回调 |
| H3 事件 | SCSI → KMDF → 应用 | "系统要你接管 / 放手" | 应用回 ack 或重新投事件槽 |
| H4 盘句柄 | 应用 → KMDF | 一块盘的生命周期 | 删盘 / 关闭完成 |

**没有第二个归还路径，也没有"归还失败"这个状态。**

## 2. "控制器"指什么

旧模型里的控制器是"每 adapter 一条全局作业队列 + target 状态表 + 单线程串行调度"。
这三样在当前实现里都已删除，不再适用。

现在说"控制器"时，指**一条按盘的控制路径**，由两段执行体组成：

1. **KMDF 的会话与盘行事务。** 每个控制命令在自己的调用线程上完成准入、盘行定位和状态
   推进；同一个盘行的并发由盘行阶段和会话的操作计数裁决；关闭只选举一个 owner。
2. **SCSI 子适配器的 flush 作业。** 每个子适配器有一条常驻 PASSIVE worker，串行执行该
   单元自己的 flush 和弹出作业；一个单元同时只有一个这样的作业在跑。

它做的：

- 决定"这次操作能不能开始"（会话是否 Active、盘行阶段、单元是否空、端点是否挂上）；
- 推进盘行和单元的状态（开始、就绪、停止、移除、空闲）；
- 给每个盘行/单元串行化生命周期，保证同一时刻只有一个拆除者或一个弹出者；
- 结算等待：等子设备启动上报、等提交引用归零、等单元监视完成、等子设备消失、
  等运行时计数归零。

它不做的：

- 不搬数据；页路径由单元的 PASSIVE page worker 完成拷贝，槽路径由单元队列推进。
- 不把短控制命令排成全局队列：短命令同步进入对应子适配器，完成即返回。
- 不持有系统 SRB；SRB 的所有权和完成权只在 SCSI 单元与它的槽队列/页路径里。
- 不按 target 编号调度，不做跨盘聚合，不维护 target 状态表。
- 不取消别的模块的 SRB，不 join 别的模块的线程。
- 不给生命周期等待发明超时；有界预算只用于宿主应答（见第 6 节）。

一句话：**控制路径是"每块盘一条、各段自己串行"，不是"全 adapter 一条、控制器统一调度"。**

## 3. 独立模块与主干

当前实现有八个独立模块。每个模块的主干图写清入口、主干、出口和它拥有的任务。

### 3.1 KMDF 会话与盘行

```text
应用 IOCTL / 文件清理 / 心跳定时器
        |
        v
[会话准入: Invalid -> Active -> Closing -> Closed]
        |
        v
[盘行: DiskHandle + generation + 阶段]
   |            |              |
 Create       Remove        数据 / 事件
   |            |              |
 子设备事务   冷拔事务       端点提交或查找
   |            |              |
 启动上报     等引用/watch   完成回调代次校验
 端点挂接     等子设备消失   完成应用请求
 ConfigureUnit
   |
 Preparing
   |
 PrepareReady (HwInitialize 常驻 worker -> KMDF)
   |
 Ready
```

- 入口：应用控制命令、file cleanup、heartbeat watchdog、子设备完成回调。
- 主干：会话状态与操作计数 → 盘行查找 → 盘行阶段转移 → 子设备/端点/单元动作。
- 出口：完成应用请求、唤醒等待中的建盘/删盘线程、启动关闭。
- 拥有的任务：会话唯一性、盘行表和 `DiskHandle` 命名空间、`generation` 分配与失效、
  每盘弹出等待项与会话级待消费表、关闭选举与关闭收尾、H3/H4 交接。

### 3.2 KMDF 子设备总线

```text
CreateDisk
  -> 总线启动闸门
  -> 子设备描述 (DiskHandle + generation)
  -> PnP 创建 PDO
  -> 等子适配器上报 PDO/FDO/VersionBe/Endpoint/Status/UnitState=Creating（最多 30 秒）
  -> 按 PDO 匹配 Starting 盘行，标成 Configuring 并记 FDO/端点
  -> 版本与端点形状相等: 建盘继续; 不等: REVISION_MISMATCH
  -> ConfigureUnit -> SubmitWatch
  -> 等 SCSI PrepareReady 请求到达（最多 30 秒）
  -> 锁内记录成功决定、发布盘行 Ready -> 完成 PrepareReady 请求
  -> 完成 CreateDisk 响应（成功）
  -> 任一步失败: 取消/失败完成 PrepareReady + 回滚盘行（不生成 DeviceRemoved）
  -> Ready 之后的外部移除走 DeviceRemoved

磁盘接口到达 (GUID_DEVINTERFACE_DISK)
  -> 磁盘 PDO
  -> 读 DEVPKEY_Device_Parent（子适配器完整实例 ID，如 YUMEDISK\SCSIADAPTER\Slot00）
  -> 与盘行引用的子适配器 PDO 实例 ID 比较
  -> 找盘行 -> 写 DEVPKEY_Device_FriendlyName
```

- 入口：建盘事务、子适配器启动上报、PnP 子设备清理、磁盘接口到达通知。
- 主干：child list 描述 → PDO 创建 → 反向上报/清理 → 盘行绑定。
- 出口：建盘结算、盘行启动/移除事件、磁盘对象友好名称。
- 拥有的任务：子设备生命周期、启动上报匹配、外部移除观测、应用友好名称写入。
  **不枚举 storport 接口、不轮询 devnode、不读签名/加载/重启状态。**

### 3.3 KMDF 传输

```text
槽命令 (读批 / 写批 / 取消 / 单元监视)
  -> 运行时准入 (槽 / 请求两个计数)
  -> 盘行端点 (SubmitRoutine)
  -> 内联结算 或 完成回调
  -> 盘行代次校验
  -> 完成应用请求 / 监视 / 事件

同步控制命令 (ConfigureUnit / RemoveUnit / DetachControl / NotifyDataChanged)
  -> 盘行端点 (SubmitRoutine)，不注册 completion token
  -> SCSI 在调用内完成；返回 STATUS_PENDING 即端点契约被破坏

停单元 (RemoveUnit)
  -> 直连 SubmitRoutine（不排 StorPort 队列）
       -> SCSI 单元锁内置 Removing/AbortRequested -> sweep 读/写队列
       -> CANCELLED 完成系统 READ/WRITE SRB；posted 读批 CANCELLED，posted 写批 SUCCESS
  -> 端点不可用: 返回明确状态，没有 StorPort 回落

短命令
  -> 本地命令 (信息查询 / 心跳) 直接应答，不碰子适配器
  -> 建盘 / 删盘 / 删全部 -> 会话控制操作计数 -> 子设备与单元事务
  -> 通知 / 接管 ack -> 请求计数 -> 直连同步命令
  -> 建盘/删盘失败写线协议头 Status；其余按命令状态返回
```

- 入口：应用请求、事件槽（KMDF 本地）、单元监视、盘行拆除的直连控制命令与 SCSI 的 `StopRoutine` 反向回调。
- 主干：准入计数 → 端点 → 完成路径。
- 出口：应用请求完成、盘行事件/监视完成、运行时计数归零。
- 拥有的任务：端点提交槽对象、运行时两个计数（`PendingSlots` / `InFlightRequests`）、同/异步传输、短命令状态回写。
  关闭等待的就是这两个计数，不是某个模块的私有队列。
- 槽从 `ControlSlotAcquire` 起进入 `Runtime->ActiveSlots`，完成时在 `Runtime->Lock` 内
  用 `CONTROL_SLOT.Settled` 认领。关闭在每盘停单元之后、`Detach` 之前
  用 `ControlRuntimeRevokeDiskSlots` 完成该盘 generation 的已提交槽，再 `Detach`、关闭
  端点并移除子设备；整轮结束用 `ControlRuntimeRevokeSlots` 扫活动表兜底。顺序见
  [`close-invariants.md` §2.1](../../protocols/driver-app/close-invariants.md#21-拆除顺序单一来源)。
  应用正常 `CANCEL_SLOT` 和 SCSI 自己的 sweep 如果先到，后到的撤销认领失败，不再完成
  请求或递减 `PendingSlots`；应用被强杀时没有取消，关闭由撤销独立收尾。
- 盘行拆除时 `ControlDiskRemoveUnit` 用 `ControlSlotSubmitControl`
  同步直连 `SubmitRoutine`，只用 `SubmitRefs` 保护调用期间的端点，不占
  `InFlightRequests`；所有直连命令（含同步控制命令）都计入同一个 `SubmitRefs`，
  没有第二套同步命令引用。这条调用同步完成，返回
  `STATUS_PENDING` 即端点契约被破坏。

### 3.4 SCSI 子适配器与单元

```text
HwInitialize 末尾
  -> 反向上报 PDO/FDO/VersionBe/Endpoint/启动状态

控制命令 (配置 / 移除单元 / 接管 ack / 数据变化；全部直连)
  -> 生命周期互斥
  -> 单元 Creating -> Preparing -> Ready -> Removing -> Terminated
       Configure: 校验 + 映射视图 -> Preparing（不发总线变化）
       PrepareReady 成功 -> Ready -> 总线变化
       PrepareReady 失败/取消 -> Terminated（不暴露）
       Remove/PnP: 关门 -> 取消读写与槽 -> 等数据空闲 -> 解映射 -> Terminated

摘端点 (DetachControl)
  -> 撤端点 + 停止 StopRoutine 回调（单元拆除不属于它）

单元监视 (WatchUnitStop)
  -> Preparing/Ready 时挂起
  -> 单元停止/适配器拆除时以成功或 CANCELLED 完成一次

Prepare worker 停止
  -> YdPrepareStop: 置 PrepareStop -> 唤醒 worker
  -> worker 看到停止后不再访问单元 -> 置 PrepareExited -> 退出
  -> 适配器停止路径等 PrepareExited
```

- 入口：`HwInitialize`/`HwFreeAdapterResources`、PnP、直连端点提交。
- 主干：子适配器生命周期 → 单元状态 → 配置/拆除/监视。
- 出口：反向上报、总线变化、完成系统 SRB、完成 KMDF 监视。
- 拥有的任务：子适配器状态、控制端点（启动上报交出）、单元几何/模式/视图、单元监视。
  **没有 target 表、没有多单元、没有媒体线程、没有事件通道。**
- 单元拆除时 sweep 读/写队列：系统 SRB 与 posted 读批以 `CANCELLED` 完成，posted 写批
  以 `STATUS_SUCCESS` 完成并先交付当时已产生的 `Closed[]`，之后才释放残余 close；`RemoveUnit` 由
  KMDF 直连调用，不经过 StorPort 队列。KMDF 关闭撤销是同一完成的
  另一条先到路径，两者都通过 `CONTROL_SLOT.Settled` 只放行一次。
- `Reads` / `Writes` 统计原始 SRB 的数据面未完成数，在 job 进入 `DoneJobs`、确定不会
  再碰数据面时递减。`YdUnitWaitDataIdle` 在 sweep 之后只等这两个计数和 `PageWrites`；
  SRB 完成发生在计数归零之后，不参与空闲判定。
- 安全弹出由 flush worker 经 `StopRoutine` 反向回调请 KMDF 交付 `StopRequest` 并等
  `StopResponse`；`YdUnitEjectFinish` 置 `Removing` 后才成功完成同意答复，再调用
  `YdUnitStopMedia` sweep；失败/超时保留设备，清 `EjectPending` 并重新接受新写。KMDF 的
  finalize work item 在 watch 成功走同一条 `ControlDiskTeardown`：等 `SubmitRefs`、
  撤销该盘 generation 的槽 owner、`Detach`、关闭端点，再交付 `DeviceRemoved` 并移除
  子设备（顺序见
  [`close-invariants.md` §2.1](../../protocols/driver-app/close-invariants.md#21-拆除顺序单一来源)）。
  ack 之前不取消。

### 3.5 SCSI 页路径

```text
READ / WRITE SRB
  -> 单元锁: Ready? Page? 范围合法? 写是否被拒绝?
  -> 取得 rundown + 页写计数++ (写) + 入页请求队列
  -> 唤醒单元 PASSIVE page worker
  -> worker 每笔: IoAllocateMdl(view.Base + offset, length)
                 + MmProbeAndLockPages (读 IoReadAccess / 写 IoModifyAccess)
  -> 锁外 RtlCopyMemory -> MmUnlockPages -> IoFreeMdl
  -> 页写计数-- + 通知进度
  -> 完成 SRB
```

- 入口：系统 READ/WRITE SRB。
- 主干：准入 → 入队 → worker 每请求锁页/拷贝 → 完成。
- 出口：SRB 异步完成、进度事件、拆除时的 worker 退出信号。
- 拥有的任务：section 视图、页请求队列、页路径单元一个 PASSIVE page worker、页写计数。
  **不预锁定整盘、不建分段 MDL，页路径不按磁盘容量设上限。**

### 3.6 SCSI 槽数据面

```text
READ SRB
  -> 分配 EventId -> 待读事件表（一个 READ SRB 一个事件）
  -> 填入已投递的读批槽 (含 DiskHandle)
  -> 应用读数据并回 ack
  -> 校验 EventId / 长度 / 载荷地址
  -> 拷贝进 SRB -> ack 结算 -> 完成 SRB

WRITE SRB
  -> 分配 EventId -> 按槽容量切 seq
  -> 待写任务 + 位图
  -> 填入已投递的写批槽
  -> 应用回 ack range (可带 DIRECT 指针)
  -> 位图记 ack（成功/失败都算消费）; 排水片段 / DIRECT 拷贝计数
  -> 成功: 首错后不再派发新分片；已发分片全部结算且两个拷贝计数归零 -> 完成 SRB
  -> 失败: 首错冻结 NextIssueSeq，已发分片全部结算且没有锁外拷贝在飞 -> 完成 SRB
  -> 批级状态: 受理后一律 SUCCESS；未受理才失败，且一项都不生效
  -> 逐项 ack 码: 0 已结算 / 1 事件已不在 / 2 无效 / 3 未尝试(未受理或页路径 idle)
  -> close 队列: 成功与失败终态都在已发分片全部结算后、锁外拷贝归零时建 close，
     随 WRITE_BATCH_RESULT.Closed[] 回传 {EventId, Status}
     （Status 是宿主 staging 的唯一终态来源）
```

- 入口：系统 READ/WRITE SRB、应用读/写批与 ack、取消命令。
- 主干：待处理表 → 已投批槽 → ack 结算 → SRB 完成。
- 出口：SRB 完成、批 owner 完成（一律成功）、逐项 ack 码与写事件 close 队列。
- 拥有的任务：读事件/读任务、写任务/写批、ack 位图、写事件 close 队列、取消与 sweep、late ack
  判定。页路径不填槽：读/写批仍被受理，但按 idle 返回。

### 3.7 SCSI flush worker

```text
SYNCHRONIZE CACHE / START STOP UNIT(LoEj=1)
  -> 分配作业 (记录当前事件水位; 弹出还取 attempt)
  -> 单元 flush 队列
  -> 每 adapter 一个 PASSIVE worker
       flush: 槽路径等水位之前写全部结算；页路径等 PageWrites 归零（5 秒）-> 完成
       eject: 等 Writes == 0、WriteCloseList 空、WriteCloseDeliveries == 0（5 秒）
              -> 调 StopRoutine 反向回调（KMDF 交付 StopRequest 并等 StopResponse，受 SRB 预算/3 秒截止）
              -> 提交 Removing -> 完成同意答复与 SRB -> sweep 读/写队列（读批 CANCELLED，写批 SUCCESS）-> 完成 watch
              -> 失败/超时: 保留设备，清 EjectPending 重新开门；不 sweep、不撤销、不拆子设备
  -> Remove/PnP: 置 Removing/Abort -> 唤醒 worker -> worker 取消作业 -> idle
```

- 入口：系统 flush SRB、弹出 CDB、拆除/卸载。
- 主干：作业入队 → worker 串行执行 → 排空谓词/接管窗口。
- 出口：SRB 完成、StopRequest 事件、单元停止。
- 拥有的任务：水位、弹出 attempt、排空预算、接管 ack 窗口、worker 停止。
  **没有控制器作业队列，也没有跨盘串行。**

### 3.8 事件通道

```text
SCSI 侧
  弹出排水完成 -> 调 StopRoutine (ConfigureUnit 交出)
              -> KMDF 登记 UrgentStops 并唤醒应用事件槽
              -> 等 StopResponse / 拆除中止 -> 同意时携应答交还 SCSI 完成

KMDF 侧
  StopRequest / DeviceRemoved -> 有挂起 POST_EVENT_SLOT 时立即交付，否则进 EventPending
  应用投 POST_EVENT_SLOT（每会话一个挂起提交）-> 先取 UrgentStops，再取 EventPending
  DeviceRemoved 由 KMDF 生成（弹出收尾 / 外部停止），不由 SCSI 生成
  关闭 -> 取消挂起提交、清 EventPending、取消 UrgentStops 等待者
```

- 入口：SCSI 弹出排水（`StopRoutine` 反向回调）、KMDF 弹出收尾/外部停止、应用投递事件槽。
- 主干：记录 → 等待项/待消费表或应用缓冲 → 应用下一次投递即消费。
- 出口：应用事件请求完成、记录被消费、关闭时取消。
- 拥有的任务：每会话唯一挂起提交、每盘一条弹出裁决等待项（`UrgentStops`）、固定 64 条的 `EventPending`、`DiskHandle` 路由、attempt 与 `Deadline` 匹配。

## 4. 资源类型

| 资源 | 归属 | 具体包含什么 | 何时存在 |
| --- | --- | --- | --- |
| 会话 | KMDF 文件对象 | 状态、`SessionId`、锁、操作计数、盘行表、每盘弹出等待项 `UrgentStops`、`EventPending` 待消费表、唯一应用事件提交、运行时两个计数、关闭事件 | 应用打开控制设备起，到 file cleanup 完成 |
| 盘行 | KMDF 会话 | `DiskHandle`、`generation`、阶段、停止种类、Prepare 握手决定/请求、`Stop` 等待项指针、子设备/PDO、启动结算、miniport 设备对象引用、端点例程、提交引用、单元监视、友好名称 | 建盘分配到删盘释放 |
| 子设备 PDO | KMDF 总线 | 硬件 ID/实例 ID（实例名按总线复用 `Slot00`–`Slot15`；WDF 子设备上下文带 `DiskHandle` 与 `generation`） | 子设备描述被报告起，到 PnP 移除/清理 |
| 控制端点 | 每盘 SCSI 子适配器 | 提交例程、miniport 上下文；KMDF 侧保存例程与代次 | 启动上报成功起，到 Detach/适配器停止 |
| 提交引用 | KMDF 盘行 | 正在 `SubmitRoutine` 内的直连调用计数和完成事件；槽命令与同步控制命令共用 | 每次直连命令临时持有 |
| 单元监视 | KMDF 盘行 + SCSI 单元 | 一个挂起监视；SCSI 在单元停止时完成一次 | 建盘成功后挂上，到单元停止/卸载 |
| 运行时槽对象 | KMDF 会话 | 自由链、token、所属盘行/代次、应用请求、完成信息 | 会话打开起，到关闭排空 |
| SCSI 子适配器 | 一个子设备实例 | storport 句柄、端点/会话锁、生命周期互斥、flush worker 与完成事件、单元 | 子设备启动起，到 `HwFreeAdapterResources` |
| 单元 | SCSI 子适配器 | 状态、路径模式、几何、只读、`DiskHandle`、UA、视图、rundown、页写计数、读/写队列与计数、flush 队列、弹出 attempt/ack 窗口、监视 | 子适配器启动起，到适配器释放 |
| section 视图 | SCSI 单元 | 系统空间基址、视图大小 | 页路径配置成功起，到单元停止 |
| 页请求 | SCSI 单元 | 原始 SRB、偏移、长度、读/写标志 | 系统 READ/WRITE 入队起，到 worker 完成/取消 |
| page worker | SCSI 单元 | 一条 PASSIVE 线程、唤醒/退出事件、请求队列 | 页路径 `ConfigureUnit` 起，到单元拆除/适配器停止；槽路径没有该线程 |
| 读任务 | SCSI 单元 | 原始 SRB、EventId、Outstanding、锁外拷贝计数、LBA/长度、已发/已结算标志 | 系统 READ 入队起，到 ack 结算完成 SRB |
| 已投读批 / 读槽 | SCSI 单元 | 批标识、输出缓冲、容量、槽数/下一个槽、分组、完成上下文、结果字段、retire 标志 | 应用投读批起，到批完成/取消/清扫 |
| 写任务 / 写 fragment | SCSI 单元 | 原始 SRB、EventId、seq 总数/已发数/已 ack 数、重复 ack 位图、排水片段计数、DIRECT 拷贝计数、最终状态 | 系统 WRITE 入队起，到完成/清扫 |
| 写事件 close | SCSI 单元 | EventId、Status | SRB 完成起，到随写批结果回传或拆除交付后释放 |
| 已投写批 / 写槽 | SCSI 单元 | 批标识、输出缓冲、槽容量/数量、下一个槽、在飞数、完成上下文、取消/flush 标志、结果字段 | 应用投写批起，到批完成/取消/清扫 |
| flush 作业 | SCSI 单元 | 作业种类（flush/弹出）、SRB、事件水位、弹出 attempt | 提交起，到 worker 执行完；`RemoveUnit` 返回前本单元的作业全部结算 |
| flush worker | SCSI 子适配器 | 一条 PASSIVE 线程、唤醒/退出/进度/abort/idle 事件 | 子适配器启动起，到停止 |
| 弹出等待项 | KMDF 盘行 + 会话 | 每盘一条 `CONTROL_STOP_WAIT`（`StopRequest` 记录、完成事件、状态），挂在 `UrgentStops` | SCSI `StopRoutine` 回调起，到裁决/超时/拆除中止 |
| 应用事件槽 | KMDF 会话 | 一个挂起 `POST_EVENT_SLOT` 请求、输出地址、容量 | 应用投递起，到交付/取消 |
| 事件待消费表 | KMDF 会话 | `EventPending` 固定 64 条，按 `DiskHandle` 合并（每盘一条最新 `DeviceRemoved`） | 事件到达且无挂起提交时，到被 `POST_EVENT_SLOT` 取走或关闭清空 |
| staging 接管窗口 | SCSI 单元 | 当前弹出 attempt、是否在等 ack、ack 状态、ack 事件；**不保存 staging 记录本身** | 排空完成后到 ack 到达/超时 |
| 子设备列表与计数 | KMDF 总线 | child list、存活子设备数、子设备消失事件、接口通知句柄 | 总线创建起，到释放硬件 |

**驱动不拥有 staging 数据。** 已 ack 未提交的记录在应用侧；驱动只保留弹出 attempt 和
接管窗口，用来判断"这条 ack 是不是当前这次弹出"。

## 5. 每类操作需要哪些资源

> **受理 = 所需资源齐备 + 受理阶段不可失败。**

| 操作 | 必需资源 | 不齐时的结果 |
| --- | --- | --- |
| 打开会话 | 控制设备、文件对象、空闲会话槽 | 已有应用会话 → `STATUS_SHARING_VIOLATION`；内核打开只用于启动上报，不建会话 |
| 建盘 | 会话 Active、控制操作准入、非 0 `DiskHandle`、盘行空位（≤16）、同句柄无存活盘行/无未消费生命周期记录、参数与几何合法、页路径的 section 可引用且大小覆盖磁盘、总线已启动 | 参数非法 → `STATUS_INVALID_PARAMETER`；存活盘行同句柄 → `STATUS_OBJECT_NAME_COLLISION`；有未消费记录 → `STATUS_DELETE_PENDING`；无空行/内存不足 → `STATUS_INSUFFICIENT_RESOURCES`；会话关闭中 → `STATUS_DELETE_PENDING`；session Broken → `STATUS_DEVICE_NOT_READY`；section 不合法 → 对应 NTSTATUS |
| 建盘（继续） | 子设备 PDO 创建、子适配器上报、版本相等、端点挂接、单元 `Creating`、监视可提交、PrepareReady 可送达 | 无上报 → 一直等；上报失败 → 该 NTSTATUS；版本不等 → `STATUS_REVISION_MISMATCH`；端点/配置/PrepareReady 失败 → 对应状态并回滚 |
| 删盘 | 会话 Active、控制操作准入、盘行存在 | 不存在 → `STATUS_NOT_FOUND`；会话关闭中 → `STATUS_DELETE_PENDING`；盘行已在 `Removing` / 冷拔中，或仍处于 `Starting` / `Configuring`（建盘事务持有）→ `STATUS_DEVICE_BUSY`；其余直接受理 |
| 删全部 | 会话 Active、控制操作准入 | 会话关闭中 → `STATUS_DELETE_PENDING`；逐盘冷拔，不受全局队列影响；`Starting` / `Configuring` 或已被其他事务持有的盘留给该事务（由该事务按自己的状态返回 BUSY 或继续收尾）或关闭；`RemoveAllDisks` 返回首个真实失败，BUSY/NOT_FOUND 表示该盘归别的事务 |
| 系统移除 / 外部停止 | 子适配器 PnP 或单元控制；KMDF 子设备清理或单元监视失败完成 | 由 PnP/适配器停止推进；KMDF 生成 `DeviceRemoved` 并释放盘行 |
| 安全弹出 | 单元 Ready，且没有另一个弹出在跑 | `Terminated` → 直接成功；`Creating` / `Preparing` / `Removing` 或已有 `EjectPending` → `SRB_STATUS_BUSY`；排空超时/应用 ack 失败 → 弹出失败、设备保留、清 `EjectPending` 并重新开门 |
| 关闭会话 | 关闭 owner 选举、控制操作归零、全部盘行可冷拔、全部子设备可消失、通知引用归零、应用事件提交可取消、运行时两个计数可归零 | 任一等待不成立 → 永久阻塞（硬挂），不放弃句柄、不保留请求 |
| 读（页路径） | 会话 Active、盘行、端点、单元 Ready/Page、范围合法、rundown 可取得、可入队 | 不满足 → SRB 立即以对应状态失败；受理后由 page worker 异步完成；不回落槽路径 |
| 读（槽路径） | 会话 Active、盘行、端点、单元 Ready/Slot、已投读批有空槽 | 单元不 Ready → 入队等待或按状态失败；没有已投批 → SRB 留在待读表，等应用投批（无界） |
| 写（页路径） | 同读，且非只读、未在弹出等待 | 只读 → `MEDIA_WRITE_PROTECTED`；弹出中 → 按 ABORTED COMMAND 拒绝，不回落槽路径 |
| 写（槽路径） | 同读，且非只读、未在弹出等待、有已投写批 | 只读/弹出中 → 立即按 sense 失败；没有已投批 → 留待写表等应用投批（无界） |
| 投事件槽 | 会话 Active、没有其他挂起提交、输出容量足够、槽标识非 0、槽内 `DiskHandle`/保留字段为 0 | 非 Active → `STATUS_DELETE_PENDING`；已有提交 → `STATUS_DEVICE_BUSY`；参数不合法 → `STATUS_INVALID_PARAMETER`；容量不足 → `STATUS_BUFFER_TOO_SMALL` |
| 接管 ack | 会话 Active、盘行/端点可见、SCSI 正在等当前 attempt | 盘不可见 → `STATUS_NOT_FOUND`/`STATUS_DEVICE_NOT_READY`；不在等待窗口或 attempt 不匹配 → `STATUS_INVALID_PARAMETER`，不改变状态 |

## 6. 等待与唯一推进方

| 等待 | 谁推进 | 性质 |
| --- | --- | --- |
| 子适配器启动上报 | 子适配器自己在 `HwInitialize` 末尾上报 | **外部不可控**；无上报就一直等，KMDF 不读 devnode、不碰签名/加载/重启、不超时 |
| 子设备消失 | PnP 子设备清理 | 外部（PnP 时序）；删盘/关闭会等它 |
| 单元监视完成 | SCSI 在单元停止/适配器拆除时完成一次 | 驱动自己强制（RemoveUnit/PnP/卸载都会触发） |
| 提交引用归零 | 端点提交返回路径（槽命令与同步控制命令） | 驱动自己强制；拆除前等它，避免回调打到已摘除的端点 |
| 控制操作归零 | 每个控制事务结束 | 驱动自己强制；关闭先翻状态再等 |
| 关闭 owner | 唯一 owner 完成整条关闭 | 驱动自己强制；后到者等关闭完成事件 |
| 运行时两个计数归零 | 槽完成/同步命令完成 | 驱动自己强制；关闭的最后一道排空 |
| 页拷贝/读拷贝/排水/DIRECT 拷贝归零 | 各自的锁外拷贝完成点 | 驱动自己强制；拆除和 flush 都看它 |
| page worker 退出 | 单元拆除置 `Removing`、标记队列 Aborted 并唤醒 | 驱动自己强制；worker 退出后才解映射 |
| 槽读/写 ack | 应用（宿主媒体） | **外部契约，无界**；活性靠心跳，回收靠关闭会话 |
| 已投批出现空槽 | 应用投下一批 | **外部契约，无界**；没有批就停在该盘的待处理表 |
| flush 水位排空 | 写 ack、排水片段、page worker 完成 | 驱动自选 30 秒预算；等的是宿主 ack，不能强制 |
| 弹出排水 | 同上 | 驱动自选 5 秒预算 |
| 弹出接管 ack | 应用回 `StopResponse` | 驱动无法强制宿主，3 秒后给出确定结果；不是兜底 |
| 心跳 | 应用周期发送 | 外部契约；10 秒无心跳触发关闭，计时用不含睡眠的时钟，S3/S4 期间的时间不算心跳超时 |
| 关闭收尾 | 上面的各计数和 PnP 事件 | 全部无界；失败表现为硬挂 |

判断标准只有一句：**等待方能不能强制让等待前进。**

- 能强制 → 允许无界等（引用归零、单元监视、拆除、关闭）。
- 不能强制但有外部契约 → 按契约预算等（flush 30 秒、弹出排水 5 秒、接管 ack 3 秒）。
- 不能强制且合同不成立 → 拒绝，并说明调用方在什么条件下可以再来。

建盘的 PDO 创建之后到子适配器上报之前是外部不可控窗口：KMDF 不做任何承诺，驱动问题由
用户解决（详见 [lifecycle-guarantees §1.1](./lifecycle-guarantees.md#11-建盘窗口pdo-创建之后)）。

## 7. 身份与状态

### 7.1 身份

- 线协议上的盘标识是应用分配的 32 位不透明 `DiskHandle`，不是 target 编号，也没有 target
  空间。建盘、删盘、读批、写批、取消、读槽事件、写槽头、盘事件、接管 ack 都用它。
- KMDF 每个盘行另有 64 位 `generation`，由会话内单调递增分配。child list 描述、WDF 子设备
  上下文、端点提交、事件完成都带 `generation`；迟到的完成先比 `generation`，不比就丢弃。
- 子设备 PnP 实例 ID 按总线复用 `Slot00`–`Slot15`，创建前预约、失败或 PDO 清理时归还；
  盘行回收不代表地址空闲。磁盘对象通过父实例 ID（与盘行当前子适配器 PDO 的完整实例 ID
  比较）映射回盘行，不从实例字符串解析盘标识。**盘行下标、`DiskHandle`、`generation`
  是三件事，不能混用。**
- SCSI 子适配器只看到一个单元（bus0/target0/lun0）。KMDF 在转发前把消息头的盘标识改写为
  0；单元自己在读槽事件/写槽头里写回应用可见的 `DiskHandle`。SCSI 不解释这个值的编码。

### 7.2 状态

| 对象 | 状态 |
| --- | --- |
| 会话 | `Invalid` → `Active` → `Closing` → `Closed` |
| 盘行 | `Free` → `Starting` → `Configuring` → `Ready` → (`Stopping` / `EjectPending`) → `Removing` → `Free` |
| 单元 | `Creating` → `Preparing` → `Ready` → `Removing` → `Terminated`；`EjectPending`/`UaPending` 是 `Ready` 的子状态 |
| 一块读 | 待处理 → 已发槽 → 已 ack/已结算 → SRB 完成；页路径是 入队 → worker 锁页/拷贝 → SRB 完成 |
| 一块写 | 待处理 → 已发 seq → 全部 ack 且锁外拷贝归零 → SRB 完成（失败时不要求未发 seq 到齐，终态立即产生）→ 已发分片消费完（成功时）→ closed 交付；页路径是 入队 → worker 锁页/拷贝 → SRB 完成 |
| 一个批 | 已投递 → 填充中 → 已 retire → owner 完成（写批一律成功） |
| 一个事件 | 已产生 → 已交付或已缓存 → 应用重新投递即消费 |
| 一个 flush/弹出作业 | 已入队 → 排空中 → (弹出)等接管 ack → 完成 |

状态里没有为错误准备的阶段。**错误不是状态，是"某一步没有发生"；失败由返回值/线协议头
状态表达，不制造可观测的中间态。**

### 7.3 已删除的旧概念

以下概念在当前实现中不存在，文档和代码都不得再引用：

- **target 状态表**、每 adapter 的 target 数组、多 target 暴露；
- **每 adapter 一条全局控制器作业队列**和单控制器线程；
- **per-target 事件槽 / latch / 事件线程**；现在只有会话级应用事件槽（`POST_EVENT_SLOT`）、
  每盘一条弹出裁决等待项和会话级待消费表；
- **`DeviceRemovedPending` 位**；同一 `DiskHandle` 被存活盘行占用时重新建盘返回
  `STATUS_OBJECT_NAME_COLLISION`，有未消费的 `StopRequest` / `DeviceRemoved` 记录时返回
  `STATUS_DELETE_PENDING`；
- 线协议里的 **TargetId 字段**和 **`QueryScsiInfo` 命令**（命令号 2 是空洞）；
- **每 target / 每 adapter 媒体 worker**；页路径在单元内有一个 PASSIVE page worker，槽路径没有 worker；
- **每 target 生命周期栅栏**；现在由盘行阶段、控制操作计数和子适配器生命周期互斥
  分别串行化。

## 8. 原子提交、拒绝与资源性质

### 8.1 原子提交

- 建盘：盘行先进入 `Starting`，子设备报告、启动上报（最多 30 秒）、端点挂接完成后
  进入 `Configuring`；随后 `ConfigureUnit`、提交单元监视，并等 SCSI 常驻 Prepare worker
  的 `PrepareReady` 请求到达（最多 30 秒）：锁内记录成功决定，发布 `Ready`，完成
  `PrepareReady` 请求，最后才完成 `CREATE_DISK`。SCSI 只在 `PrepareReady` 请求完成后
  推进到 `Ready` 并发总线变化，所以发布永远先于单元暴露；应用看到 `CREATE_DISK` 成功时
  单元已是 `Ready`。任一步失败（SCSI 报失败、child 消失、关闭取消握手、等待超时）都
  以失败完成 `CREATE_DISK` 并回滚（取消 PrepareReady 握手、按拆除流水线 `Detach` 并
  移除子设备、释放 section、盘行回 `Free`）；建盘失败的盘不产生 `DeviceRemoved`。
- 单元配置：几何/模式/section 全部校验并映射成功之后，在单元锁内一次性安装；安装后
  单元是 `Preparing`，要等 PrepareReady 成功才 `Ready` 并发总线变化。失败时视图不落地。
- 弹出：排空成功后才经 `StopRoutine` 反向回调交付 `StopRequest`；应用 `StopResponse`
  成功后才停单元、sweep 两侧残留请求并撤销该盘槽 owner。失败时设备保留，清
  `EjectPending` 并重新接受新写，应用状态不变；关闭 / 强杀不等 ack，直接冷拔。
- 删盘 / 关闭：先把盘行置为 `Removing`，之后不再接受新的提交；已交出的 SRB/批由 SCSI
  sweep 结算或转移给最后一个锁外持有者。

### 8.2 三类资源性质

| 性质 | 例子 | 谁负责 | 准入时怎么办 |
| --- | --- | --- | --- |
| **承诺资源** | 盘行空位、子设备 PDO、section 可映射、单元为空、端点可挂接 | 控制路径在受理前检查 | 不齐就拒绝，零副作用 |
| **背压** | 已投批槽、单元队列深度、应用事件提交 | 模块自己 | 不是"缺失"，排队；只有容量配错才拒绝 |
| **可强制回收** | 在飞 SRB、已发槽、页拷贝、排水片段、DIRECT 拷贝 | 模块自己取消/等自己收完 | 准入不检查；拆除时由模块负责 |

把第二类当成第一类，就会出现"干什么都拒绝"；把第三类当成第一类，就会在准入时去等，
重新引入互等。

### 8.3 拒绝语义

拒绝码只有一种语义：`STATUS_DEVICE_BUSY`、`STATUS_INSUFFICIENT_RESOURCES`、
`STATUS_OBJECT_NAME_COLLISION`、`STATUS_DELETE_PENDING`、`STATUS_INVALID_PARAMETER`
或会话 Broken/关闭中的 `STATUS_DEVICE_NOT_READY` / `STATUS_DELETE_PENDING`，且
**拒绝时什么都没做**。

- 控制操作不受全局队列影响；`RemoveDisk` 在盘行 `Starting` / `Configuring` / `Removing`
  或冷拔中返回 `STATUS_DEVICE_BUSY`，其余直接受理；
- 安全弹出只有单元 `Ready` 才进入流程，`Terminated` 直接成功，`Creating` / `Preparing` /
  `Removing` 或已有 `EjectPending` 返回 `SRB_STATUS_BUSY`；
- 承诺资源不齐 → 拒绝；
- 可强制回收的资源不参与拒绝。

### 8.4 外部不可控失败不是中间态

"资源齐备"不等于"环境永远可用"。子适配器可能永远不上报，PnP 可能把子设备移除推迟到
重启，宿主可能消失。这些都不是可预置资源，也不做补偿与回滚：它们让会话终止或让本次
操作停在明确的外部等待上。终点因此只有两个：**成功，或者环境没了。**

## 9. 反例

- **不要恢复 target 状态表或全局控制器队列**：每块盘一个子适配器、一个单元，控制路径
  已经按盘分开；再加全局表只会重新制造跨盘耦合。
- **不要用 target 编号做盘身份**：线协议只有 `DiskHandle`；盘行下标、`DiskHandle`、
  `generation` 必须分开。
- **不要用超时兜底生命周期等待**：单元监视、引用归零、子设备消失、关闭排空都由驱动或
  PnP 推进，超时只会把"不知道是否安全"变成泄漏或崩溃。
- **不要把有界预算用到驱动能强制的地方**：30/5/3 秒只属于宿主 ack 窗口。
- **不要在盘行计数上做决定**：盘行阶段回答"外部能不能进来"，队列计数只回答"我这边还
  有没有活"；决定由控制路径做。
- **不要在 `Session` 锁内调用 miniport、等 PnP、等计数**：这些等待都在锁外。
- **不要在 SRB 完成前释放仍在锁外拷贝的缓冲**：页拷贝、排水片段、DIRECT 拷贝各有计数，
  最后一个持有者才能完成。
- **不要让旧 `generation` 的完成命中新盘行**：所有完成路径先比代次。
- **不要把 `StopRequest` 和 `DeviceRemoved` 当成同一种所有权**：前者需要应用
  `StopResponse` 才完成弹出（由 `StopRoutine` 反向回调等待裁决），后者只是通知；两者共用
  会话事件通道，但语义不同。

## 10. 自检与落地形态

### 10.1 三问

每一轮改动前后用这三问核对：

1. 每个交接点，所有权是否只有一方？
2. 每个状态，是否只有一个持有者/写入者？
3. 每个等待，推进方是否唯一、且分类正确（可强制 / 外部有界 / 外部不可控）？

三问里任何一条不成立，就不是错误路径的问题，是主干形状的问题。

### 10.2 落地形态

```text
windows/YumeDiskKMDF/YumeDiskKMDF/
  bus/         子设备列表、PDO、启动上报、外部清理、磁盘友好名称
  session/     会话表、盘行、事件通道与弹出裁决、关闭选举与收尾
  control/     IOCTL 分发、消息封装、section 引用
  transport/   同步 miniport IOCTL、直连端点控制命令、端点提交槽、运行时计数
  device/      控制设备、文件对象会话、单应用会话预约
  driver/      KMDF 入口、总线启动/释放

windows/YumeDiskSCSI/YumeDiskSCSI/
  adapter/     子适配器启停、PnP、能力、启动反向上报
  unit/        单元状态、配置、拆除、安全弹出、单元监视
  media/       section 视图、页请求队列、页路径单元 PASSIVE page worker
  queue/read   读批、读事件、ack 结算
  queue/write  写批、seq、位图、DIRECT 拷贝、取消
  queue/batch  批公共逻辑；queue/lifecycle flush / 弹出作业 worker
  scsi/        CDB 分发、sense、SRB 完成
  control/     直连控制命令与端点闸门

windows/shared/yumedisk_proto.h   线协议与组件版本的唯一来源
```

### 10.3 版本策略

| 版本 | 谁是权威 | 能不能动 |
| --- | --- | --- |
| 组件版本 `YUMEDISK_COMPONENT_VERSION_BE` | `windows/shared/yumedisk_proto.h` | 不能动：AppKernel 在打开会话时比对 KMDF，KMDF 在每次建盘时比对子适配器上报 |
| INF `DriverVer` | 由构建从组件版本生成 | 固定跟随组件版本，重装不再改第四段 |

2026-12-08 起版本固定为 `0.1.2.2`，继续按这个号演进；版本是唯一协议门槛，
`0.1.2.2` 不与旧 AppKernel 兼容，也不引入能力位。构建不再用 INF revision
（不传 `-p:YumeDriverInfRevision`）。同版本重装时 PnP 不会替换驱动包，流程固定为：先
`pnputil /delete-driver <oemNN> /uninstall` 清掉旧包，再
`pnputil /add-driver ... /install`。
