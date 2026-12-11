# 干净重写实施要点（SCSI 与 KMDF）

本文是 2026-12-11 重写的执行说明。两个驱动按 `docs/tmp/2026-12-11-per-disk-adapter.md` 的模型从零实现，
不保留旧架构的兼容分支。旧实现备份在 `C:\tmp\yume-back-2026-12-11\`，只用作数据面算法的参考，
不得复制控制器、会话、生命周期、多 target、friendly name 等旧结构。

## 0. 已完成的前置改动（不要重复修改）

- `windows/shared/yumedisk_proto.h` 已增加：
  - `YUMEDISK_CREATE_DISK.Flags`，位 0 = Page（`YUMEDISK_CREATE_DISK_FLAG_PAGE`）；`FriendlyName` 字段保留但驱动忽略。
  - 内部命令 `YumeDiskCommandConfigureUnit = 40`、`RemoveUnit = 41`、`WatchUnitStop = 42`。
  - `YUMEDISK_CONFIGURE_UNIT`（Flags/SectorSize/ReadOnly/SectorCount/DiskSizeBytes/MediaSection）、`YUMEDISK_REMOVE_UNIT`。
- `windows/AppKernel/src/protocol/disk.c` 已按 `PageDelivery` 设置 `Flags`；AppKernel 其它代码不动。
- `YumeDiskSCSI.inf` 只保留子设备模型 `YumeDisk\SCSIAdapter`，显示名 "Yume Disk 控制器"；`YumeDiskKMDF.inf` 显示名 "Yume Disk 总线"。
- 两个项目目录只保留 `.sln`、`.vcxproj`、`.vcxproj.filters`、`.inf`；源文件全部删除，由本轮重写。
  vcxproj 里旧的 `ClCompile/ClInclude` 列表还在，必须替换成新文件列表，工程设置（KMDF 版本、WDK、签名目标）保持不变。

## 1. 全局硬约束

1. **一个 adapter 一个盘**：SCSI 每个实例只有 bus0/target0/lun0；没有多 target 表、TargetId 解析、REPORT LUNS 多单元。
2. **一个盘一个子适配器**：KMDF 是总线，按盘创建/删除子 PDO；应用与 AppKernel 的公开 API 不变，会话级 TargetId 由 KMDF 维护并改写为本地 0。
3. **清理只有两条路径**：安全弹出（系统 START STOP UNIT）与冷拔（RemoveDisk、会话关闭、surprise、卸载、外部移除）。
4. **没有 friendly name 功能**：删除 KMDF 的友好名称模块与磁盘接口通知；设备显示名完全由 INF 的 DeviceDesc 决定；`CreateDisk.FriendlyName` 忽略。
5. **路径模式建盘时固定**：页路径只走视图，槽路径只走批队列；StartIo 不逐 I/O 尝试页路径、失败不回退。
6. **页路径采用预锁定视图 + StartIo 内联拷贝**：ConfigureUnit 里映射 section、按磁盘大小建 MDL 并 `MmProbeAndLockPages`；
   StartIo 里锁内快照 base/size、锁外拷贝、当场完成。不要每 I/O MDL、不要媒体 worker。
7. **页路径下投来的 ReadBatch/WriteBatch 仍然受理**，按 idle 返回（不填槽、不报错、不拒绝）。
8. **等待与原子性**按计划：建盘成功或什么都没做；冷拔由 miniport 强制完成、PnP 移除不可强制无超时；安全弹出保留 5+3 秒预算；
   UnitWatch 每个 token 恰好完成一次；聚合点只有每盘 UnitWatch 与会话关闭。
9. **不修改** `windows/AppKernel`（除已改的 disk.c）、`windows/BackendRust`、`windows/rust-cli`、`windows/shared`（除已改的头文件）。
10. **不保留兼容分支**：不写“旧协议/旧行为兼容”，不写双路径探测。

## 2. 内部协议（KMDF ↔ SCSI）

沿用现有 endpoint 机制：AttachControl 返回 miniport 的 `SubmitRoutine` 与 `MiniportContext`；KMDF 直接调用
`SubmitRoutine(Context, CompletionContext, Message, Size, Token)`。返回 `STATUS_PENDING` 表示 miniport 持有 token，
以后恰好调用一次 `CompletionRoutine(CompletionContext, Token, Status)`；其它返回值表示当场完成。

- **同步命令**（KMDF 用 IOCTL_SCSI_MINIPORT 发）：QueryScsiInfo(2)、AttachControl(30)、DetachControl(31)、Heartbeat(6)、
  ConfigureUnit(40)、RemoveUnit(41)、AdoptStagingAck(34)、NotifyDataChanged(7)。
- **异步命令**（endpoint）：ReadBatch(32)、WriteBatch(33)、SubmitEventSlot(28)、WatchUnitStop(42)、CancelSlot(25)。
- Header.TargetId：KMDF 转发时一律改写为 0；miniport 只接受 0；事件记录里的 TargetId 由 miniport 写 0，KMDF 改写回盘 id。
- ConfigureUnit：媒体到达。`Flags` 位 0 = Page；page 时 `MediaSection` 是 section 对象指针（KMDF 已解析并持有引用），
  miniport 负责映射与预锁定；成功即媒体就绪、发总线变化；失败不保留映射。
- RemoveUnit：冷拔。关门、取消在飞读写与槽、停单元、发总线变化；UnitWatch 完成后 miniport 不再持有任何资源。
- WatchUnitStop：KMDF 在 ConfigureUnit 成功后提交，miniport 保存 token；单元停止时用 `STATUS_SUCCESS` 完成，
  被取消/移除时用 `STATUS_CANCELLED` 完成；DetachControl/卸载时必须完成所有挂起的 watch。
- SubmitEventSlot：miniport 只产生 `StopPending`（安全弹出）；把 `YUMEDISK_DISK_EVENT` 写进缓冲并完成。TargetRemoved 由 KMDF 生成。

## 3. SCSI 文件布局与职责

```text
driver/main.c          DriverEntry、HwStorFindAdapter/Initialize/StartIo/ResetBus/AdapterControl/UnitControl/FreeAdapterResources
core/defs.h            YD_ADAPTER/YD_UNIT、标签、原型、内联原子/锁辅助
core/memory.c          ExAllocatePool2/ExFreePool 封装
core/protocol.c        消息校验、Srb 应答、QueryScsiInfo 应答
control/control.c      同步命令分发（Attach/Detach/Heartbeat/ConfigureUnit/RemoveUnit/AdoptStagingAck/NotifyDataChanged）
control/endpoint.c     SubmitRoutine：ReadBatch/WriteBatch/SubmitEventSlot/WatchUnitStop/CancelSlot 的分发与 token 管理
unit/unit.c             单元状态：媒体、路径模式、start/stop、UnitWatch 完成条件、总线变化
media/media.c           section 映射/预锁定/解映射、页路径内联拷贝（含 rundown 保护）
queue/read/read.c       读 SRB 受理、切片、pending 表（槽路径）
queue/read/batch.c      读批提交/ack/retire/idle（槽路径）
queue/write/write.c     写 SRB 受理、切片、排水（槽路径）
queue/write/ack.c       写 ack 结算（含 gone 位图）
queue/write/batch.c     写批提交/retire/完成（槽路径）
queue/batch/shared.c    批槽地址计算与校验等共享辅助
queue/event/event.c     每 adapter 事件通道（SubmitEventSlot、StopPending 投递）
queue/lifecycle/flush.c flush worker：SYNCHRONIZE CACHE、安全弹出排水、AdoptStagingAck 等待
scsi/commands.c         CDB 处理（单单元）：INQUIRY、READ CAPACITY、MODE SENSE、REPORT LUNS、TEST UNIT READY、
                        READ/WRITE 6/10/12/16、SYNCHRONIZE CACHE、START STOP UNIT、REQUEST SENSE、UA
scsi/sense.c            sense/status 辅助
adapter/adapter.c       能力、PnP、UnitControl、BusChange
```

行为要点：

- `HwStorInitialize`：单元 0 存在、媒体为空；只初始化状态与同步对象，不建 worker。
- ConfigureUnit：校验模式与几何；page 时映射视图并按 `DiskSizeBytes` 建 MDL、锁定、取系统地址；槽路径不碰 section；
  成功后置媒体、`StorPortNotification(BusChangeDetected)`；失败解映射并返回错误。
- StartIo：EXECUTE_SCSI 走 CDB 处理；页路径的 READ/WRITE 直接在 StartIo 内完成（快照、锁外拷贝、`RequestComplete`），
  任何异常都按未就绪/取消失败，不退回槽；槽路径的 READ/WRITE 进队列。
- 槽路径数据面规则（批格式、槽轮转、idle 返回、AIMD、ack gone 位图、写 DIRECT、flush 水位）从备份的
  `YumeDiskSCSI\queue\read|write\*`、`queue\event\event.c`、`queue\lifecycle\flush.c` 移植，删除 TargetId 与多单元，
  只保留单单元版本。批结构、状态码、wire 字段不得改动。
- 安全弹出：START STOP UNIT 到单元时压住 SRB；关门、排水（flush worker 等写水位）、投 StopPending（attempt）、
  等 AdoptStagingAck（5+3 秒）；成功完成系统 SRB、停单元、清视图、发总线变化；失败则 SRB 失败、单元停在 EjectPending。
- 冷拔（RemoveUnit）：关门后立即取消所有读写 SRB、槽、批（以 STATUS_CANCELLED 完成应用批），停单元、清视图、发总线变化。
- reset/abort 类命令直接成功、不做任何事（与当前模型一致）。

## 4. KMDF 文件布局与职责

```text
driver/main.c          DriverEntry、EvtDeviceAdd（控制设备、接口、队列、子设备列表配置、work item）、EvtDevicePrepareHardware
device/device.c        控制设备创建、文件生命周期回调、清理
bus/bus.c              子设备列表配置、EvtChildListCreateDevice（DeviceID/HardwareID/InstanceID、WdfDeviceCreate）、
                       启动失败观测（PDO 的 DevNodeStatus/ProblemCode）、标记 missing
bus/disk.c             盘节点：Phase、子设备、endpoint、TargetId 改写、事件提交、WatchUnitStop、心跳、
                       建盘/拆盘事务、外部移除收尾
transport/miniport.c   storport 接口枚举/通知、同步命令发送、Attach/Detach
transport/slot.c       异步 slot 提交/完成（应用请求 ↔ miniport token），会话 runtime 计数
transport/runtime.c    准入计数、排空、slot 池
session/session.c      每文件会话：SessionId、心跳线程、事件 fan-in 队列、关闭编排
control/ioctl.c        应用命令分发：Create/Remove/RemoveAll/Query/Heartbeat/ReadBatch/WriteBatch/
                       SubmitEventSlot/CancelSlot/AdoptStagingAck/NotifyDataChanged，按 TargetId 路由到盘节点
control/message.c      消息构建/校验、应用缓冲映射（KernelVa）、输出缓冲
core/defs.h            控制设备/盘节点/会话结构、原型
core/memory.c          分配封装
```

行为要点：

- 子设备：硬件 ID/DeviceID `YumeDisk\SCSIAdapter`，InstanceID = 盘 id 字符串；创建后等 storport 接口出现并握手；
  失败判定：服务线程里查 PDO 的 `DEVPKEY_Device_DevNodeStatus` / `ProblemCode`，`DN_HAS_PROBLEM` 即失败（没有内核启动失败通知）。
- 报告子设备必须在设备启动后：在 `EvtDevicePrepareHardware` 入队 work item，由 work item 调
  `WdfChildListAddOrUpdateChildDescriptionAsPresent`；不要在 `EvtDeviceAdd` 或扫描回调里添加（实测不枚举）。
- 建盘事务：校验 → 分配盘 id → 添加子设备 → 等接口与握手 → Attach → ConfigureUnit（section 引用在此期间持有）→
  挂 WatchUnitStop → 回应用成功；任一步失败按相反顺序回滚（撤 watch、Detach、标记 missing、释放 id、回错误）。
  页路径入口校验：section 大小不小于 `DiskSizeBytes`，且 `DiskSizeBytes == SectorCount × SectorSize`；槽路径不解析 section、不校验、不拒绝。
- 拆盘事务：置 Stopping → RemoveUnit → 等 UnitWatch（盘节点自己的异步槽）→ 标记 missing → 子设备移除完成 →
  释放盘 id、完成 RemoveDisk 应答。
- 安全弹出：单元自己走完排水与 ack 后完成 WatchUnitStop；KMDF 在此时生成 TargetRemoved（不等子设备移除）、
  标记 missing、释放盘 id。
- 事件 fan-in：应用每会话一个挂起事件槽；KMDF 每个有盘节点各挂一个 SubmitEventSlot；任一完成即完成应用请求；
  应用再次提交时只重新武装刚触发的子适配器；没有挂起槽时按盘缓存一条 TargetRemoved；会话关闭先撤内部提交再完成应用请求。
- 外部移除（设备管理器禁用/移除）：子设备清理/移除是观测点；Phase 为 Ready 时生成 TargetRemoved、释放盘 id；
  Phase 为 Removing 时视为本次移除完成。
- 关闭：停新命令 → 逐盘冷拔（Starting 回滚）→ 等全部子设备移除 → 撤内部事件提交 → 以 `STATUS_CANCELLED`
  完成应用挂起的批与事件槽 → 关 transport。
- 无 friendly name、无磁盘接口通知、无 `WdfDeviceInitSetExclusive` 之外的多会话支持（本轮保持 exclusive 单会话）。

## 5. 构建

```text
MSBuild.exe windows/YumeDiskSCSI/YumeDiskSCSI.sln -p:Configuration=Release -p:Platform=x64 -p:ApiValidator_Enable=false
MSBuild.exe windows/YumeDiskKMDF/YumeDiskKMDF.sln -p:Configuration=Release -p:Platform=x64 -p:ApiValidator_Enable=false
```

MSBuild 路径：`C:\opt\MicrosoftVisualStudio\2026\Community\MSBuild\Current\Bin\MSBuild.exe`。
两个工程必须编译通过（warning 可暂时保留，error 清零）；vcxproj 的源文件列表要更新为新文件。
不要安装驱动、不要改 VM、不要提交 git；完成后报告新增/修改的文件和构建结果。

## 6. 参考范围（只读备份）

- 数据面算法参考：`C:\tmp\yume-back-2026-12-11\YumeDiskSCSI\YumeDiskSCSI\queue\read\*`、`queue\write\*`、
  `queue\event\event.c`、`queue\lifecycle\flush.c`、`media\media.c`、`scsi\commands.c`、`scsi\sense.c`、`core\protocol.c`。
- KMDF 消息/缓冲/slot 参考：`C:\tmp\yume-back-2026-12-11\YumeDiskKMDF\YumeDiskKMDF\transport\miniport\miniport.c`、
  `transport\slot\slot.c`、`transport\runtime.c`、`control\ioctl.c`、`control\media\section.c`、`control\file.c`、`core\memory.c`。
- 不要参考旧 `core\controller.c`、`core\state.c`、`session\session.c`、`device\friendly_name.c`、任何多 target 代码。

## 7. 验收核对（实现完成后由主会话执行）

除构建与 VM 集成测试外，逐条核对实现是否达到计划里的独立性与耦合面保证：

1. **盘节点独立**：盘节点之间没有共享锁、没有互调；共享状态只剩会话的盘 id 表与事件队列，且调用 miniport/PnP 都在锁外。
2. **边的保证**：
   - 应用 ↔ 会话：命令恰好一次应答；事件恰好一次投递或缓存；关闭时挂起的批与事件槽以 `STATUS_CANCELLED` 完成。
   - 会话 → 盘节点：不持表锁调用，同一盘不并发进入两次。
   - 盘节点 ↔ 单元：一个 token 一次提交，撤销后不再调用；miniport 每个 token 恰好完成一次（取消/移除也完成）。
   - 盘节点 ↔ PnP：不超时、不重试；移除完成前不释放盘 id；安全弹出生事件在单元停止时；标记移除用 `WdfChildListUpdateChildDescriptionAsMissing`。
   - 单元 → PnP：媒体转换时恰好一次总线变化。
   - 安装器：SCSI 与磁盘策略 INF 只入库，只有 KMDF 建根设备。
3. **原子性与有界**：建盘成功或什么都没做（回滚顺序正确）；ConfigureUnit 失败解映射；UnitWatch 恰好一次；冷拔由 miniport 强制完成、PnP 移除无超时；安全弹出保留 5+3 秒预算与 EjectPending。
4. **资源**：建盘逐项检查承诺资源；没有全局作业队列；背压与可强制回收按计划分类；会话盘数上限明确拒绝。
5. **没有兼容路径**：无多 target、无 TargetId 解析、无 friendly name、无磁盘接口通知、无旧协议分支；路径模式只按 `Flags` 分支，StartIo 不回退。
