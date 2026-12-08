# 驱动协议与行为契约（YumeDiskKMDF / YumeDiskSCSI 重写依据）

本文是重写 `windows/YumeDiskKMDF` 与 `windows/YumeDiskSCSI` 的唯一协议依据。
读者不需要、也不允许读旧实现：凡是新实现必须与旧实现保持一致的外部可观察行为，
都写在这里；旧实现内部的函数划分、状态机写法和模块边界不写。

本文只描述**契约**：

- 线格式（字段、宽度、偏移、对齐）以 `windows/shared/yumedisk_proto.h` 为准，
  本文逐字段抄录并补充语义；
- 行为以“外部能观察到什么”为准；
- 旧实现里自相矛盾或看起来是 bug 的地方，统一放在[第 12 节 待确认](#12-待确认)，
  本文不替它选。

## 0. 定位、范围与核对方法

### 0.1 三层与两个驱动

```text
应用（AppKernel / 业务宿主）
  -> CreateFile(YumeDiskKMDF 控制设备接口 GUID_YUMEDISK_CONTROL)
  -> DeviceIoControl(IOCTL_YUMEDISK_APP_COMMAND)
YumeDiskKMDF
  -> 唯一控制会话、heartbeat/watchdog、slot 代理
  -> 打开 YumeDiskSCSI 的 storageport 接口，AttachControl 换回 SubmitRoutine
  -> 短命令走 IOCTL_SCSI_MINIPORT（同步、阻塞），槽命令走 SubmitRoutine（直连）
YumeDiskSCSI
  -> Storport 虚拟 miniport，多 target（Path=0, Target=0..254, Lun=0）
  -> per-target 读/写队列、事件槽、媒体直通、系统 SRB 完成
```

应用不直接调用 `YumeDiskSCSI`；`YumeDiskKMDF` 是它唯一的控制端点客户端。
因此“直连端点”的调用者固定是 KMDF，端点参数里的 `MiniportContext` /
`CompletionContext` / `Token` 都由 KMDF 产生。

### 0.2 本文的核对来源（只用于追溯，不是实现要求）

| 事实 | 核对位置 |
| --- | --- |
| 线格式 | `windows/shared/yumedisk_proto.h`（唯一来源） |
| KMDF 命令分发与逐命令校验 | `YumeDiskKMDF/control/ioctl.c` 的 `ControlEvtIoDeviceControl` 与 `ControlHandle*` |
| KMDF 本地应答（QueryKmdfInfo / Heartbeat） | 同文件的 `ControlHandleQueryKmdfInfo` / `ControlHandleHeartbeat` |
| KMDF 槽代理与端点握手 | `transport/slot/slot.c`、`transport/miniport/miniport.c`、`transport/runtime.c` |
| KMDF 会话、watchdog、关闭 | `session/session.c`、`control/file.c`、`device/device.c` |
| SCSI 命令分发 | `YumeDiskSCSI/control/control.c` 的 `DiskHandleIoControlSrb`（IOCTL）与 `DiskSubmitControlCommand`（端点） |
| 数据面 | `queue/read/*`、`queue/write/*`、`queue/event/event.c`、`queue/queue.c`、`queue/slot/slot.c` |
| 生命周期、flush、reset、媒体 | `core/job.c`、`queue/lifecycle/*`、`media/worker.c`、`adapter/adapter.c` |
| SRB 状态与 sense | `scsi/scsi.c`、`scsi/commands.c`、`scsi/sense.c`、`core/protocol.c` |
| 构建与签名 | `*.vcxproj`、`*.inf`、`*.sln`、`windows/shared/YumeDriverSelfSign.*` |

### 0.3 不在本文范围

- 应用侧（AppKernel、BackendRust、tauri-client、rust-cli）的内部行为；
- 网络协议、缓存、介质实现；
- 产品级的 UI / 配置流程。

应用当前行为**不是**契约。本文只规定驱动对应用的假设，以及应用必须满足的条件。

## 1. 术语、地址与所有权

### 1.1 地址名词

| 名字 | 谁填 | 指向什么 | 在什么上下文有效 | 驱动能做什么 |
| --- | --- | --- | --- | --- |
| `Header` 里的字段 | 应用 / KMDF | 控制消息头 | 消息缓冲区生命周期内 | 读写 |
| `READ_BATCH.KernelVa` / `WRITE_BATCH.KernelVa` | **KMDF 代理** | 本请求 `METHOD_OUT_DIRECT` 输出缓冲的系统映射 | 从提交到该 WDFREQUEST 完成 | 读写；写 RESULT / EVENT / 槽 |
| `READ_BATCH.Capacity` / `WRITE_BATCH.Capacity` | **KMDF 代理** | 上述输出缓冲的字节数 | 同上 | 只读 |
| `SUBMIT_EVENT_SLOT.Slot.KernelVa` / `.Capacity` | **KMDF 代理** | `POST_EVENT_SLOT` 输出缓冲的系统映射与长度 | 从提交到该请求完成 | 写 16 字节事件记录 |
| `READ_BATCH_ACK.PayloadVa` | 应用 | 应用媒体缓冲里的读数据 | ack 结算期间；提交者线程、PASSIVE | 只读拷贝 |
| `READ_BATCH_ACK.PayloadOffset` | 应用 | 相对 `KernelVa` 的偏移 | 同上 | 只读拷贝 |
| `WRITE_ACK_RANGE.SourceVa` | 应用 | DIRECT 写的源数据（通常在批输出缓冲里） | ack 结算期间；提交者线程、PASSIVE | 只读拷贝 |
| `WRITE_ACK_RANGE.MediaVa` | 应用 | DIRECT 写的目的地（应用媒体缓冲） | 同上 | 只写拷贝 |
| `READ_SLOT_EVENT` / `WRITE_SLOT_HEADER` 的字段 | 驱动 | 驱动写给应用的槽内容 | 批完成之前 | 写 |
| `RESULT` 的字段（`READ_BATCH_RESULT` / `WRITE_BATCH_RESULT`） | 驱动 | 批结果头，写在 `KernelVa` 起始处 | 批完成之前 | 写 |

内部名字 `ResultVa` 就是 `KernelVa` 在 SCSI 里的副本；两者是同一个地址，不是两个字段。

### 1.2 三条地址规则（违反即数据面全挂）

1. **不得对 ack 里的地址字段做 `ProbeForRead` / `ProbeForWrite`，也不得按指针值判断地址空间。**
   `KernelVa` 是 KMDF 给出的内核系统映射；`PayloadVa` / `SourceVa` / `MediaVa` 是提交进程
   的用户地址。两者混在同一组字段里，`ProbeFor*` 会把内核地址判成非法用户地址。
   提交 `2c7822f1` 加过一组 `ProbeFor*`，结果所有读/写 ack 被拒、
   `STATUS_INVALID_USER_BUFFER`，网络盘无法枚举分区，随后整组删除。
2. **只做非零、长度上限、事件/序号范围校验；真正的拷贝放在 `__try/__except` 里**，
   失效地址按 `STATUS_INVALID_USER_BUFFER` 返回，不 bugcheck。
3. **ack 的载荷地址只在结算这条 ack 的线程上解引用。** 生产路径上这条线程就是提交
   `DeviceIoControl` 的应用线程，进程上下文正确、IRQL 为 PASSIVE。驱动不保证其他
   上下文能解引用应用的用户地址。

### 1.3 所有权

| 对象 | 所有者 | 归还方式 |
| --- | --- | --- |
| 应用 `WDFREQUEST`（同步命令） | KMDF | 命令返回时完成 |
| 应用 `WDFREQUEST`（READ_BATCH / WRITE_BATCH / POST_EVENT_SLOT） | KMDF，直到 miniport 回调或 sweep | 回调 / sweep 后完成 |
| miniport 收到的 SRB | SCSI，直到 `StorPortNotification(RequestComplete)` | 完成后归端口驱动 |
| 批（read batch / write batch） | SCSI，直到填满 / 冲刷 / 取消 / 拆除 | 完成其 owner 后释放 |
| 事件槽 | SCSI（每 target 一个），直到交付事件或拆除 | 交付后完成 owner |
| 目标实例（Instance） | SCSI，每次 Create 递增 | 拆除后回 Empty |

## 2. 公共消息头、版本与命令总表

### 2.1 `YUMEDISK_HEADER`（48 字节）

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 4 | `Size` | 整条消息字节数（头 + payload）。必须 >= 48，且 >= 48 + `PayloadLength`；不得超过缓冲区长度 |
| 4 | 4 | `Command` | 命令号，见 2.3 |
| 8 | 4 | `Status` | 命令状态（NTSTATUS 同宽）。请求里被忽略，应答里由驱动写 |
| 12 | 4 | `Reserved0` | 必须为 0；驱动应答时写 0 |
| 16 | 8 | `SessionId` | 控制会话标识。**请求里的值会被 KMDF 覆盖**，应用可以填 0 |
| 24 | 8 | `TxId` | 批标识 / 事件槽 SlotId，见逐命令说明 |
| 32 | 4 | `TargetId` | 目标盘，合法范围 0..254 |
| 36 | 4 | `Flags` | 命令标志；只有 `RemoveAllDisks` 用 bit0 |
| 40 | 4 | `PayloadLength` | payload 字节数 |
| 44 | 4 | `Reserved1` | 必须为 0 |

payload 从偏移 48 开始。48 是 8 的倍数，所有含 64 位字段的 payload 结构在自然对齐下
其 64 位字段都是 8 字节对齐；结构体按自然对齐（x64 / ARM64，8 字节）。

`YUMEDISK_MESSAGE` = `Header` + `UCHAR Payload[1]`；`YUMEDISK_MESSAGE_BASE_SIZE` = 48
（`FIELD_OFFSET(..., Payload)`，不是 `sizeof`）。

### 2.2 版本

- 三个组件（KMDF、SCSI、App）各只维护一个 `VersionBe`，格式 `A.B.C.D`，每段 0..255，
  按大端序存放在 `UINT32` 里。当前值 `YUMEDISK_COMPONENT_VERSION_BE = 0.1.2.1`。
- 版本号同时是二进制版本、协议版本、行为契约版本。**只按相等判定兼容**，没有能力位、
  没有降级。
- `QueryKmdfInfo` 返回 KMDF 的 `VersionBe`；`QueryScsiInfo` 返回 SCSI 的 `VersionBe`。
- 应用必须在进入工作态之前校验 `KMDF.VersionBe == App.VersionBe` 且
  `SCSI.VersionBe == App.VersionBe`；任一失败即拒绝工作，不得继续。
- KMDF 打开 SCSI 时也做同样的校验：`QueryScsiInfo` 的签名必须是 `YMDISK1`、
  `VersionBe` 必须等于自己的 `YUMEDISK_COMPONENT_VERSION_BE`；签名不符返回
  `STATUS_NOT_FOUND`，版本不符返回 `STATUS_REVISION_MISMATCH`。失败即会话打开失败，
  不存在“退回每条命令一条 IRP”的降级路径。

### 2.3 命令号总表（15 个定义）

| 值 | 命令 | 入口 | 传输 | 说明 |
| ---: | --- | --- | --- | --- |
| 0 | `Invalid` | — | — | 不是有效命令 |
| 1 | `QueryKmdfInfo` | App → KMDF | KMDF 本地 | 版本查询 |
| 2 | `QueryScsiInfo` | App → KMDF → SCSI | 同步 IOCTL | 签名 + 版本 |
| 3 | `CreateDisk` | App → KMDF → SCSI | 同步 IOCTL | 建盘 |
| 4 | `RemoveDisk` | App → KMDF → SCSI | 同步 IOCTL | 删指定 target |
| 5 | `RemoveAllDisks` | App → KMDF → SCSI | 同步 IOCTL | 删全部；bit0 = 会话关闭 |
| 6 | `Heartbeat` | App → KMDF | KMDF 本地 | 保活，不转发 |
| 7 | `NotifyDataChanged` | App → KMDF → SCSI | 同步 IOCTL | 通知总线数据变化 |
| 8..22 | 未分配 | — | — | 其中 20/21/22 是已删除的单槽命令，不得重用 |
| 23 | 保留空洞 | — | — | 原独立写 ack 命令，已删除，不得重用 |
| 24 | 未分配 | — | — | 原 SubmitSlot，已删除，不得重用 |
| 25 | `CancelSlot` | App → KMDF → SCSI | **同步 IOCTL** | 按 TxId 取消整批 |
| 26 | 未分配 | — | — | — |
| 27 | `PostEventSlot` | App → KMDF | KMDF 本地 | 投递事件槽；KMDF 翻成 28 |
| 28 | `SubmitEventSlot` | KMDF → SCSI | 直连端点 | 内部命令，App 不得直接发送 |
| 29 | 未分配 | — | — | — |
| 30 | `AttachControl` | KMDF → SCSI | 同步 IOCTL | 注册控制端点 |
| 31 | `DetachControl` | KMDF → SCSI | 同步 IOCTL | 取回控制端点 |
| 32 | `ReadBatch` | App → KMDF → SCSI | 直连端点 | 上一批读 ack + 本批读槽 |
| 33 | `WriteBatch` | App → KMDF → SCSI | 直连端点 | 上一批写 ack + 本批写槽 |
| 34 | `AdoptStagingAck` | App → KMDF → SCSI | **同步 IOCTL** | staging 接管结果 |

关于“槽命令走端点”的文档与实现差异（25/34）见[第 12 节](#12-待确认)。

### 2.4 命令与 Header 字段组合

| 命令 | `Size` | `PayloadLength` | `TargetId` | `TxId` | `Flags` |
| --- | --- | --- | --- | --- | --- |
| 1 QueryKmdfInfo | >= 48；输出缓冲 >= 52 | 必须 0 | 忽略 | 忽略（回显） | 忽略（回显） |
| 2 QueryScsiInfo | **>= 60**（响应要放 12 字节） | 忽略，建议 0 | 忽略 | 忽略（回显） | 忽略（回显） |
| 3 CreateDisk | >= 48+296 | **必须 296** | 与 payload 的 `TargetId` 相等 | 忽略 | 忽略 |
| 4 RemoveDisk | >= 48+8 | >= 8（建议 8） | 与 payload 的 `TargetId` 相等 | 忽略 | 忽略 |
| 5 RemoveAllDisks | >= 48 | 忽略，建议 0 | 忽略 | 忽略 | bit0 = 会话关闭；其余 0 |
| 6 Heartbeat | >= 48 | 忽略，建议 0 | 忽略（回显） | 忽略（回显） | 忽略（回显） |
| 7 NotifyDataChanged | >= 48 | 必须 0 | 0..254，且目标可见 | 忽略 | 忽略 |
| 25 CancelSlot | >= 48+16 | **必须 16** | 与 payload 的 `TargetId` 相等 | 忽略 | 忽略 |
| 27 PostEventSlot | >= 48；输出缓冲 >= 16 | 必须 0 | 0..254 | **SlotId，必须非 0** | 忽略 |
| 28 SubmitEventSlot | 由 KMDF 生成（88） | 必须 40 | 0..254 | 忽略 | 0 |
| 30 AttachControl | 88 | 必须 40 | 忽略 | 忽略 | 忽略 |
| 31 DetachControl | 88 | 必须 40 | 忽略 | 忽略 | 忽略 |
| 32 ReadBatch | 48 + 24 + 32×AckCount | 24 + 32×AckCount | 0..254 | **SlotCount>0 时必须非 0** | 忽略 |
| 33 WriteBatch | 48 + 32 + 48×AckCount | 32 + 48×AckCount | 0..254 | **SlotCount>0 时必须非 0** | 忽略 |
| 34 AdoptStagingAck | >= 48+16 | >= 16（建议 16） | 0..254 | 忽略 | 忽略 |

“忽略”表示该字段不参与判定；同步命令的应答会把请求里的 `TxId` / `TargetId` / `Flags`
原样带回，`SessionId` 由 KMDF 覆盖成当前会话号。

## 3. 控制命令逐条契约

每条命令都按同一模板写：入口与路径、Header 约束、输入 payload、输出、语义、失败。
“怎么核对出来的”见下表（旧实现的函数名只用于追溯；新实现按本文重写，不需要读它们）。

| 命令 | KMDF 入口（`control/ioctl.c` 分发后） | SCSI 入口 |
| --- | --- | --- |
| 1 QueryKmdfInfo | `ControlHandleQueryKmdfInfo`（本地） | — |
| 2 QueryScsiInfo | `ControlProxyMessage` → `ControlProxyCommand` | `DiskHandleIoControlSrb` → `DiskHandleQueryScsiInfo` |
| 3 CreateDisk | `ControlValidateCreateDiskRequest` + `ControlMediaSectionPrepare` + `ControlProxyMessage` | `DiskHandleIoControlSrb` → `DiskHandleCreateDisk` → 作业槽 |
| 4 RemoveDisk | `ControlFriendlyNameCancelTarget` + `ControlProxyMessage` | `DiskHandleIoControlSrb` → `DiskHandleRemoveDisk` → 作业槽 |
| 5 RemoveAllDisks | `ControlFriendlyNameCancelAll` + `ControlProxyMessage` | `DiskHandleIoControlSrb` → `DiskHandleRemoveAllDisks` → 作业槽 |
| 6 Heartbeat | `ControlSessionHeartbeat` + `ControlHandleHeartbeat`（本地） | — |
| 7 NotifyDataChanged | `ControlValidateNotifyDataChangedRequest` + `ControlProxyMessage` | `DiskHandleIoControlSrb` → `DiskHandleNotifyDataChanged` |
| 25 CancelSlot | `ControlValidateCancelSlotPayload` + `ControlProxyMessage` | `DiskHandleIoControlSrb` → `DiskHandleCancelSlotIoctl` |
| 27 PostEventSlot | `ControlHandlePostEventSlot` → `ControlProxySubmitEventSlotAsync` | 由 28 号到达 |
| 28 SubmitEventSlot | — | `DiskSubmitControlCommand` → `DiskHandleSubmitEventSlotIoctl` |
| 30 AttachControl | `ControlAttachMiniportEndpoint` | `DiskHandleIoControlSrb` → `DiskHandleAttachControl` |
| 31 DetachControl | `ControlDetachMiniportEndpoint` | `DiskHandleIoControlSrb` → `DiskHandleDetachControl` |
| 32 ReadBatch | `ControlValidateReadBatchPayload` → `ControlProxyReadBatchAsync` → `ControlSubmitSlotMessage` | `DiskSubmitControlCommand` → `DiskHandleReadBatchIoctl` |
| 33 WriteBatch | `ControlValidateWriteBatchPayload` → `ControlProxyWriteBatchAsync` → `ControlSubmitSlotMessage` | `DiskSubmitControlCommand` → `DiskHandleWriteBatchIoctl` |
| 34 AdoptStagingAck | `ControlProxyMessage` | `DiskHandleIoControlSrb` → `DiskHandleAdoptStagingAck`（端点分发里也有同一处理） |

### 3.1 QueryKmdfInfo（1）

- 路径：App → KMDF，本地应答，不碰 SCSI。
- 输入：`PayloadLength` 必须为 0；payload 无。
- 输出：`YUMEDISK_MESSAGE`，`Size = 52`、`PayloadLength = 4`、`Status = STATUS_SUCCESS`、
  `Command = 1`、`SessionId` = 当前会话、`TxId`/`TargetId`/`Flags` 回显；
  payload 为 `YUMEDISK_KMDF_INFO`。
- `YUMEDISK_KMDF_INFO`（4 字节）：

| 偏移 | 宽度 | 字段 |
| --- | ---: | --- |
| 0 | 4 | `VersionBe` = `YUMEDISK_COMPONENT_VERSION_BE` |

- 输出缓冲必须 >= 52；IOCTL 完成信息 = 52。
- 失败：会话非 Active → 直接以 `STATUS_DEVICE_NOT_READY`（Invalid）或
  `STATUS_DELETE_PENDING`（Closing/Closed）完成，无消息体；`PayloadLength != 0` →
  `STATUS_INVALID_PARAMETER`；输出缓冲不足 → `STATUS_BUFFER_TOO_SMALL`。

### 3.2 QueryScsiInfo（2）

- 路径：App → KMDF → SCSI，同步 IOCTL（`IOCTL_SCSI_MINIPORT`）。
- 输入：payload 无；`PayloadLength` 不校验，建议 0。
- **关键**：`Header.Size` 同时是 KMDF 对输出缓冲的最小要求，也是 SCSI 判断响应是否有
  空间放 `YUMEDISK_SCSI_INFO` 的依据。请求必须把 `Size` 预置为 >= 60，输出缓冲也必须
  >= 该 `Size`。旧 KMDF 打开 miniport 时就是按 60 发的。
- 输出：`Size = 60`、`PayloadLength = 12`、`Status = STATUS_SUCCESS`；
  payload 为 `YUMEDISK_SCSI_INFO`。

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 4 | `VersionBe` | SCSI 组件版本 |
| 4 | 8 | `AdapterSignature[8]` | 固定 `"YMDISK1"` 加一个 NUL 字节（7 字符 + `\0`） |

- 失败：`Size < 60` → `STATUS_BUFFER_TOO_SMALL`。
- 该命令在会话关闭闸门之后仍然放行（用于诊断），也不参与会话号认领。

### 3.3 CreateDisk（3）

- 路径：App → KMDF → SCSI，同步 IOCTL；SCSI 侧在作业槽里执行（PASSIVE worker）。
- 输入 payload：`YUMEDISK_CREATE_DISK`（296 字节）。

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 4 | `TargetId` | 0..254 |
| 4 | 4 | `SectorSize` | 必须非 0 |
| 8 | 4 | `ReadOnly` | 非 0 = 只读盘 |
| 12 | 4 | `ReadSplitBytes` | 读分片上限；0 = 不拆分；非 0 时必须 >= `SectorSize` 且按扇区对齐 |
| 16 | 8 | `SectorCount` | 必须非 0，且 `<= MAXULONGLONG / SectorSize` |
| 24 | 8 | `DiskSizeBytes` | 仅作携带；**SCSI 不使用**，容量按 `SectorCount * SectorSize` 计算 |
| 32 | 8 | `MediaSection` | 应用填 section 句柄；KMDF 校验并替换成 `SECTION_OBJECT` 指针后转发；0 = 无映射视图，走批量 slot/ack |
| 40 | 256 | `FriendlyName[128]` | 宽字符设备名；`[127]` 必须是 `L'\0'`；空串 = 不设置 |

- 校验（KMDF）：`PayloadLength` 必须**恰好** 296；`TargetId <= 254`；
  `FriendlyName[127] == 0`。`MediaSection != 0` 时：`ZwQueryObject(ObjectTypeInformation)`
  必须是 `"Section"`，`ObReferenceObjectByHandle(UserMode, SECTION_MAP_READ|SECTION_MAP_WRITE)`
  成功；句柄是调用进程的用户句柄。KMDF 在同步调用返回后才释放自己那份引用；SCSI 必须
  在 CreateDisk 返回之前完成映射，否则 section 可能在映射前失效。
- 校验（SCSI）：`TargetId < MaxTargets(255)` 且 `<= 254`；`SectorSize != 0`；
  `SectorCount != 0`；`ReadSplitBytes` 为 0 或满足上述对齐；乘法不溢出。
- 语义：
  - 目标必须处于 `Empty`；`Ready` 返回 `STATUS_OBJECT_NAME_COLLISION`，其他状态返回
    `STATUS_DEVICE_NOT_READY`。
  - `MediaSection != 0` 时 `MmMapViewInSystemSpace`，请求大小为
    `SectorCount * SectorSize`；映射返回的实际大小小于请求大小 →
    `STATUS_INVALID_PARAMETER`（视图被丢弃）。视图保持 pageable，不 page-in 整盘。
  - 有视图时按需启动该 target 的 PASSIVE 媒体 worker（第一笔直写也可能触发）。
  - 递增 target 的 `Instance` 并重置该 target 的队列、latch、`SystemConfirmed`、
    `EjectPending`、`DirectWritePause`。
  - 写入 `SectorSize` / `ReadSplitBytes` / `SectorCount` / `ReadOnly` / 媒体视图，
    `State = Ready`、`Configured = TRUE`、`PendingDataChangedUa = FALSE`。
  - 发 `StorPortNotification(BusChangeDetected)`。
  - 返回时盘已可见，系统随后枚举（INQUIRY / READ CAPACITY / 读 LBA 0）。
- 输出：`Size = 48`、`PayloadLength = 0`、`Status` = 结果。
- 失败：参数错误 `STATUS_INVALID_PARAMETER`；作业槽满（64）`STATUS_INSUFFICIENT_RESOURCES`；
  worker 已停 `STATUS_DELETE_PENDING` / `STATUS_DEVICE_NOT_READY`；映射失败原样返回。
- 副作用：KMDF 在建盘前登记 `FriendlyName`，失败或删盘时撤销；KMDF 在 PnP 磁盘接口到达时
  把名字写到对应 PDO 上。名字机制的可观察契约：KMDF 订阅磁盘接口到达通知
  （`GUID_DEVINTERFACE_DISK` 的 arrival），按实例 ID 前缀
  `SCSI\DISK&VEN_ZIGHTCH&PROD_YUMEDISK\` 解析末尾的 Path/Target/Lun 十六进制字节
  （Path 必须 0、Lun 必须 0、Target <= 254），把待写名字写到该 PDO 的
  `DEVPKEY_Device_FriendlyName`（`{a45c254e-df1c-4efd-8020-67d146a850e0},14`）。
  通知注册失败必须让设备创建失败，不能启动一个静默失去该能力的设备；注销必须用
  `IoUnregisterPlugPlayNotificationEx`。

### 3.4 RemoveDisk（4）

- 路径：App → KMDF → SCSI，同步 IOCTL；SCSI 在作业槽里执行。
- 输入 payload：`YUMEDISK_REMOVE_DISK`（8 字节）。

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 4 | `TargetId` | 0..254；**SCSI 以它为准** |
| 4 | 4 | `Flags` | 保留，必须 0 |

- 校验：KMDF 不校验 payload；SCSI 要求 `PayloadLength >= 8`、`TargetId` 合法。
- 语义：
  - 取该 target 的 `Instance` 快照；
  - `Ready -> Removing`（同一把锁内）：`Configured = FALSE`、`ReadOnly = FALSE`、
    `PendingDataChangedUa = FALSE`、`EjectPending = 0`，摘掉媒体视图（清字段，
    unmap 交给 PASSIVE work item）；
  - 以 `STATUS_DEVICE_NOT_CONNECTED` 结算该实例的 pending 读/写 SRB、事件槽和
    posted 批；写请求/写批若还有 payload 在锁外拷贝，完成推迟到最后一个持有者；
  - 状态 `Removing -> Empty`（仅当实例号仍是快照值）；
  - `BusChangeDetected`。
  - 返回后仍可能有少量 WRITE SRB 或写槽 owner 未完成；应用在这些 completion 到达前
    不得复用自己投出的 `WRITE_BATCH` 输出缓冲。
- 输出：`Size = 48`、`PayloadLength = 0`、`Status = STATUS_SUCCESS`。
- 失败：目标不是 `Ready` → `STATUS_NOT_FOUND`；作业槽拒绝 → 同 CreateDisk。
- FriendlyName：KMDF 用 **Header.TargetId** 撤销待写名字，SCSI 用 **payload.TargetId**
  执行动作；两者必须相等（见[待确认](#12-待确认)）。

### 3.5 RemoveAllDisks（5）

- 路径：App → KMDF → SCSI，同步 IOCTL；SCSI 在作业槽里执行。
- 输入：payload 无；`Flags` bit0 = `YUMEDISK_SESSION_CLOSE_FLAG`。
- 语义：
  - `closeSession = (Flags & 1) != 0`。
  - 关闭会话时，**在入队之前**同步执行：置 `ControlEndpointClosing = 1`、清
    `ControlCompletionRoutine`（端点不再接受槽命令）；清 `CurrentSessionId = 0`。
    `NextEventId` **不清零**（adapter 生命周期内单调，见 §7.4 与 §12 #11）。此后只有
    `AttachControl` / `DetachControl` / `QueryScsiInfo` / `RemoveAllDisks` 还能从 IOCTL
    进入；其余返回 `STATUS_DELETE_PENDING`。
  - 作业体：快照全部 target 的 `Instance`；对 0..254 逐个 `Ready -> Removing`；
    以 `STATUS_CANCELLED`（关闭）或 `STATUS_DEVICE_NOT_CONNECTED`（非关闭）结算
    pending SRB、事件槽、posted 批；状态回 `Empty`；`BusChangeDetected`。
  - 幂等：关闭闸门放行重复的 `RemoveAllDisks`。
- 输出：`Size = 48`、`PayloadLength = 0`、`Status = STATUS_SUCCESS`（清扫完成）。
- 失败：作业槽拒绝 → `STATUS_INSUFFICIENT_RESOURCES` / `STATUS_DELETE_PENDING` /
  `STATUS_DEVICE_NOT_READY`。
- 关闭路径的额外承诺见[第 7.1 节](#71-会话状态与关闭)。

### 3.6 Heartbeat（6）

- 路径：App → KMDF，本地应答，不转发。
- 输入：`PayloadLength` 不校验，建议 0。
- 语义：会话必须 Active 且 miniport 句柄与 `SessionId` 都在；成功则刷新
  `LastHeartbeatTick`，把 10 秒 watchdog 重新计时（stop + start）。
- 输出：`Size = 48`、`PayloadLength = 0`、`Status = STATUS_SUCCESS`、
  `Command = 6`、`SessionId` = 当前会话、`TxId`/`TargetId`/`Flags` 回显；
  IOCTL 完成信息 = 48。
- 失败：会话非 Active → `STATUS_DEVICE_NOT_READY` / `STATUS_DELETE_PENDING`；
  输出缓冲 < 48 → `STATUS_BUFFER_TOO_SMALL`。
- watchdog：定时器每 10 秒触发一次；若距上次 heartbeat 已 >= 10 秒，watchdog 自己
  执行关闭（与 file cleanup 同一条路径）。心跳恢复不能救活已关闭的会话。

### 3.7 NotifyDataChanged（7）

- 路径：App → KMDF → SCSI，同步 IOCTL。
- 输入：`PayloadLength` 必须 0（KMDF 与 SCSI 都校验）；`TargetId` 0..254。
- 语义：目标必须 `Configured && Ready`，否则 `STATUS_NOT_FOUND`。成功时置位
  “数据已变化” UA latch（若尚未置位），并发
  `StorPortAsyncNotificationDetected(..., RAID_ASYNC_NOTIFY_FLAG_MEDIA_STATUS)`。
- UA 的消费规则：READ CAPACITY(10/16)、TEST UNIT READY、MODE SENSE(6/10)、VERIFY、
  READ、WRITE 在下发前检查该 latch；命中则本条命令以
  `SRB_STATUS_ERROR` + `CHECK CONDITION` + sense `UNIT ATTENTION / 0x28 / 0x00` 失败，
  并清 latch。REQUEST SENSE 直接读取并消费它，返回同样的 sense。INQUIRY 不消费。
- 输出：`Size = 48`、`PayloadLength = 0`、`Status = STATUS_SUCCESS`。

### 3.8 CancelSlot（25）

- 路径：App → KMDF → SCSI，**同步 IOCTL**（见[待确认](#12-待确认)）。
- 输入 payload：`YUMEDISK_CANCEL_SLOT`（16 字节）。

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 8 | `SlotId` | 要取消的批的 `TxId`，必须非 0 |
| 8 | 4 | `SlotType` | 1 = 读，2 = 写 |
| 12 | 4 | `TargetId` | 0..254，必须等于 Header.TargetId |

- 校验：KMDF 要求 `PayloadLength` 恰好 16、`SlotId != 0`、`TargetId <= 254`、
  `SlotType ∈ {1,2}`；SCSI 还要求 payload `TargetId == Header.TargetId`。
- 语义：
  - 读：在该 target 的 posted 读批里按 `BatchId == SlotId` 找；找不到 →
    `STATUS_NOT_FOUND`。找到则整批摘下，把 `EventCount = NextSlot`、
    `PendingReadCount = 0` 写进该批的 `KernelVa`，以 `STATUS_CANCELLED` 完成批 owner。
    **已经发出去的读槽对应的读请求不摘除**，仍由应用后续 `READ_BATCH` ack 按
    `EventId` 结算（或用 `PayloadVa` 指向别处，或按 `PayloadOffset` 落回这块缓冲）。
  - 写：在 posted 写批里按 `BatchId == SlotId` 找；找不到 → `STATUS_NOT_FOUND`。
    `InFlight != 0`（还有 payload 在写）时只置 `CancelRequested`，由最后一个排水片段
    完成，命令仍返回 `SUCCESS`；否则摘链并以 `STATUS_CANCELLED` 完成，
    `FilledCount = NextSlot`、`PendingWriteCount = 0`。已经发出去的写槽对应的写请求
    留在 `PendingWrites`，由后续写 ack 结算。
  - 取消只 retire 批的 owner，不完成系统 SRB，也不替应用伪造 ack。
- 输出：`Size = 48`、`PayloadLength = 0`、`Status = STATUS_SUCCESS`。
- 失败：字段非法 → `STATUS_INVALID_PARAMETER`；批不存在 → `STATUS_NOT_FOUND`。

### 3.9 PostEventSlot（27）

- 路径：App → KMDF，本地入口；KMDF 翻成内部的 `SubmitEventSlot`（28）走直连端点。
- 输入：`PayloadLength` 必须 0；`TargetId` 0..254；**`TxId` 是 SlotId，必须非 0**。
- 输出：一个 `YUMEDISK_DISK_EVENT`（16 字节），写在 `METHOD_OUT_DIRECT` 输出缓冲的
  偏移 0 处。输出缓冲必须 >= 16。
- KMDF 侧：
  - 每 target 只允许一个挂起的事件槽；已有则 `STATUS_DEVICE_BUSY`（不联系 SCSI）。
  - 构造 28 号消息：`Slot.SessionId` = 当前会话，`Slot.SlotId` = `Header.TxId`，
    `Slot.TargetId` = Header.TargetId，`Slot.KernelVa` = 输出缓冲系统映射，
    `Slot.Capacity` = 输出缓冲字节数，`Slot.Flags = 0`。
- 语义：请求可能长时间 `STATUS_PENDING`，直到该 target 有事件（StopPending /
  TargetRemoved）或 target 拆除 / 会话关闭。**输出缓冲在整个挂起期间必须保持有效**。
- 完成：
  - 成功：事件记录写入输出缓冲；IOCTL 完成信息 = 16。
  - 失败：状态为 SCSI 返回的状态；完成信息 = 0。
- 失败状态：`STATUS_DEVICE_BUSY`（槽已被占用）、`STATUS_DEVICE_NOT_CONNECTED`
  （target 不可见 / 已移除）、`STATUS_INVALID_PARAMETER`（`TxId == 0`、TargetId 非法、
  输出缓冲 < 16）、`STATUS_DELETE_PENDING`（关闭中）。
- 事件记录 `YUMEDISK_DISK_EVENT`：

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 4 | `EventKind` | 1 = TargetRemoved，2 = StopPending |
| 4 | 4 | `Flags` | StopPending：本次弹出 attempt；TargetRemoved：0 |
| 8 | 4 | `Status` | StopPending：`STATUS_SUCCESS`；TargetRemoved：`STATUS_DEVICE_DOES_NOT_EXIST` |
| 12 | 4 | `Reserved0` | 0 |

- 事件按 `EventKind` 分别 latch；同一 target 同时有两者时**先交付 StopPending，再交付
  TargetRemoved**，互不覆盖。

### 3.10 SubmitEventSlot（28，内部）

- 路径：KMDF → SCSI，直连端点。App 直接发 28 到 KMDF 会被 `STATUS_INVALID_DEVICE_REQUEST`
  拒绝。
- 输入 payload：`YUMEDISK_SUBMIT_EVENT_SLOT`（40 字节），内含
  `YUMEDISK_EVENT_SLOT_DESCRIPTOR`：

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 8 | `SessionId` | 必须等于 Header.SessionId |
| 8 | 8 | `SlotId` | 必须非 0；只用于校验，不参与事件匹配 |
| 16 | 4 | `TargetId` | 必须等于 Header.TargetId，0..254 |
| 20 | 4 | `Reserved0` | 0 |
| 24 | 8 | `KernelVa` | 输出缓冲地址，必须非 0 |
| 32 | 4 | `Capacity` | 必须 >= 16 |
| 36 | 4 | `Flags` | 0 |

- 语义：目标必须 `Configured && Ready`，否则 `STATUS_DEVICE_NOT_CONNECTED`；该 target
  已有挂起槽 → `STATUS_DEVICE_BUSY`；否则登记槽，若已有 latch 的事件则立即交付
  （可能发生在 `SubmitRoutine` 返回之前）。
- 返回：`STATUS_PENDING` 表示槽被保留，完成时通过回调返回最终状态；其他值表示当场
  结算，不会再有回调。
- 完成时事件记录写在 `KernelVa` 的 16 字节里；失败时 `KernelVa` 不被写。

### 3.11 AttachControl（30）

- 路径：KMDF → SCSI，同步 IOCTL。
- 输入 payload：`YUMEDISK_CONTROL_ENDPOINT`（40 字节）。

| 偏移 | 宽度 | 字段 | 方向 | 含义 |
| --- | ---: | --- | --- | --- |
| 0 | 4 | `Version` | 双方 | 必须 2 |
| 4 | 4 | `Size` | 双方 | 必须 40 |
| 8 | 8 | `CompletionRoutine` | KMDF 填 | 完成例程地址，必须非 0 |
| 16 | 8 | `MiniportContext` | SCSI 填 | SCSI 自己的上下文，必须非 0 |
| 24 | 8 | `SubmitRoutine` | SCSI 填 | 提交例程地址，必须非 0 |
| 32 | 8 | `DetachRoutine` | 未使用 | KMDF 填 0；见[待确认](#12-待确认) |

- 校验（SCSI）：`PayloadLength == 40`；`Version == 2`；`Size == 40`；
  `CompletionRoutine != 0`；`MiniportContext == 0` 且 `SubmitRoutine == 0`
  （分隔线以上的字段由调用方填、以下由 miniport 填）。不满足 →
  `STATUS_REVISION_MISMATCH`。端点已被占用 → `STATUS_DEVICE_BUSY`。
- 语义：登记完成例程、清 `ControlEndpointClosing`；若 `Header.SessionId != 0`，
  认领会话（`CurrentSessionId = SessionId`）并把 `NextEventId = 0`；填
  `MiniportContext` 和 `SubmitRoutine`。**端点是设备级的，不是会话级的**；一个
  端点被占用时 attach 失败，不静默共享。
- 输出：同一 payload 回填 `MiniportContext` / `SubmitRoutine`；`Size = 88`、
  `PayloadLength = 40`、`Status = STATUS_SUCCESS`。
- KMDF 校验应答：返回字节 >= 88；`Version` / `Size` 不变；`SubmitRoutine != 0`；
  `MiniportContext != 0`；否则 `STATUS_DEVICE_PROTOCOL_ERROR`。attach 失败即会话
  打开失败，不回落到每条命令一条 IRP。

### 3.12 DetachControl（31）

- 路径：KMDF → SCSI，同步 IOCTL。
- 输入：`Version = 2`、`Size = 40`；其余字段无意义。
- 语义：清 `ControlCompletionRoutine`；回填 `MiniportContext`（SCSI 上下文）、
  `SubmitRoutine = 0`。**不校验会话号，幂等。**
  `ControlEndpointClosing` **不清**：闸门只由 `AttachControl` 打开，detach 之后保持
  关闭；关闭会话后的迟到 detach 不能把闸门重新放行。
  此后 miniport 不再发起任何回调；detach 之前保留的槽不会再被报告。
- 输出：`Size = 88`、`PayloadLength = 40`、`Status = STATUS_SUCCESS`。
- KMDF 只在 attach 成功过（`ControlSubmitRoutine != 0`）时才发送 detach；失败时
  不能把端点字段清零当成成功。
- 端点生命周期属于会话：关闭顺序固定为“清扫 → 排空计数 → 停 runtime → detach →
  关闭 miniport 句柄”。

### 3.13 ReadBatch（32）

见[第 6.2 节](#62-read_batch)。命令级摘要：

- 路径：App → KMDF → SCSI，直连端点。
- 输入：`[YUMEDISK_READ_BATCH][AckCount × YUMEDISK_READ_BATCH_ACK]`。
- 输出缓冲：`[YUMEDISK_READ_BATCH_RESULT][SlotCount × YUMEDISK_READ_SLOT_EVENT][载荷区]`。
- `SlotCount == 0`：冲刷，结算 ack 后立即完成该 target 所有未满的批，命令同步返回
  `STATUS_SUCCESS`。
- `SlotCount > 0`：登记批，返回 `STATUS_PENDING`；批在填满 / 冲刷 / 取消 / 拆除时完成。
- `AckCount` 最大 64，`SlotCount` 最大 64。

### 3.14 WriteBatch（33）

见[第 6.3 节](#63-write_batch)。命令级摘要：

- 路径：App → KMDF → SCSI，直连端点。
- 输入：`[YUMEDISK_WRITE_BATCH][AckCount × YUMEDISK_WRITE_ACK_RANGE]`。
- 输出缓冲：`[YUMEDISK_WRITE_BATCH_RESULT][SlotCount × SlotCapacity]`。
- `SlotCount == 0`：冲刷，结算 ack 后立即收回该 target 所有已填过数据的写批，同步返回
  `STATUS_SUCCESS`。
- `SlotCount > 0`：登记批，返回 `STATUS_PENDING`。
- `AckCount` 最大 64，`SlotCount` 最大 32。

### 3.15 AdoptStagingAck（34）

- 路径：App → KMDF → SCSI，同步 IOCTL（见[待确认](#12-待确认)）。
- 输入 payload：`YUMEDISK_ADOPT_STAGING_ACK`（16 字节）。

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 4 | `Status` | 0 = 接管成功；其他 = 失败 |
| 4 | 4 | `AdoptedCount` | 诊断，不参与决策 |
| 8 | 4 | `RemainingCount` | 诊断，不参与决策 |
| 12 | 4 | `Reserved` | 必须回显 StopPending 事件的 `Flags`（attempt） |

- 校验：`PayloadLength >= 16`；`TargetId` 0..254。
- 接受条件：该 target 正在等 ack（`StopAckWaiting != 0`）且
  `StopAttempt == Reserved`。接受则记录 `Status` 并唤醒等待方；否则返回
  `STATUS_INVALID_PARAMETER`，**不改变任何状态**（旧 attempt 的迟到 ack 不会落进
  新一次窗口）。
- 输出：`Size = 48`、`PayloadLength = 0`、`Status = STATUS_SUCCESS`（已接受）。
- 语义：`Status == 0` 时弹出 SRB 成功完成，系统随后移除 unit；`Status != 0`、无 ack
  或 3 秒超时时弹出失败，设备保留，驱动撤掉尚未交付的 StopPending 并清
  `EjectPending`，下一次弹出可以重走。

## 4. IOCTL 面

### 4.1 KMDF 控制设备

| 项 | 值 |
| --- | --- |
| 设备接口 GUID | `GUID_YUMEDISK_CONTROL = {72d587ef-ab50-490a-9ff2-9072cde51d42}` |
| 打开方式 | 独占（同一时刻只允许一个 file object） |
| IOCTL | `IOCTL_YUMEDISK_APP_COMMAND` = `CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)` = `0x00222403` |
| 输入 | `YUMEDISK_MESSAGE`（头 + payload），由 I/O manager 复制成系统缓冲 |
| 输出 | `METHOD_OUT_DIRECT`：输出缓冲是系统映射，长度 = 调用方给的输出长度 |
| 队列 | 默认队列，并行分发；设备执行级别 Passive |

设备由 INF 以 `Root\YumeDiskKMDF` 创建；`WdfDeviceCreateDeviceInterface` 发布上述 GUID。
第二个 `CreateFile` 得到 `STATUS_SHARING_VIOLATION`。打开失败（miniport 打不开、
`QueryScsiInfo` 签名/版本不符、attach 失败）会让 `CreateFile` 直接失败；不会出现
“打开了但只能走慢路径”的会话。

### 4.2 输入消息校验（所有命令共用）

1. 输入长度 >= 48，否则 `STATUS_BUFFER_TOO_SMALL`。
2. `PayloadLength <= MAXULONG - 48`，否则 `STATUS_INVALID_PARAMETER`。
3. `Size >= 48`、`Size <= 输入缓冲长度`、`Size >= 48 + PayloadLength`，否则
   `STATUS_INVALID_PARAMETER`。
4. 命令不在分发表里 → `STATUS_INVALID_DEVICE_REQUEST`（无消息体）。

### 4.3 输出缓冲规则（容易漏）

- **同步代理命令**（2/3/4/5/7/25/30/31/34）：KMDF 要求
  `输出缓冲长度 >= 请求的 Header.Size`。它把输入消息（`48 + PayloadLength` 字节）
  复制进输出缓冲，清 `Header.Size` 字节，再以同一个缓冲作为 miniport 的输入和输出。
  因此应用必须按“响应至少和请求一样大”来给输出缓冲；`QueryScsiInfo` 还必须把
  `Size` 预置到 >= 60。
- **槽命令**（32/33/27）：输出缓冲就是数据面缓冲，布局见第 6 节；没有消息头。
  KMDF 用 `WdfRequestRetrieveOutputBuffer` 取得系统映射和长度，填进
  `KernelVa` / `Capacity`。应用在请求里填 0 / 0，转发前被覆盖。
- 同步代理命令完成后，KMDF 把响应里的 `Header.SessionId` 强制改回当前会话号；
  其余 Header 字段（`TxId` / `TargetId` / `Flags`）是请求的回显。
- 同步代理命令的 IOCTL 状态 = miniport 的 `ReturnCode`；响应 `Header.Status` 也是
  同一个 NTSTATUS。传输层错误（会话未就绪、缓冲不足、miniport 协议错误）只出现在
  IOCTL 状态里，没有消息体。
- 槽命令的 IOCTL 状态 = 批/事件最终状态；READ_BATCH / WRITE_BATCH 成功时完成信息 =
  输出缓冲长度；SubmitEventSlot 成功时完成信息 = 16。

### 4.4 SCSI 私有 miniport IOCTL（KMDF → SCSI 同步路径）

| 项 | 值 |
| --- | --- |
| IOCTL | `IOCTL_SCSI_MINIPORT` |
| 结构 | `SRB_IO_CONTROL`（28 字节）+ `YUMEDISK_MESSAGE` |
| `HeaderLength` | 28 |
| `Signature` | `"YMDISK1"` |
| `ControlCode` | `YUMEDISK_MINIPORT_CONTROL_CODE = 0x8001` |
| `Timeout` | 3600（秒），平台侧兜底；驱动的等待本身没有超时 |
| `Length` | 消息区容量（>= 48） |
| 缓冲 | 输入与输出是同一块缓冲（原地应答） |

SCSI 校验：`DataBuffer != NULL`；`DataTransferLength >= 28 + 48`；
`HeaderLength == 28`；签名匹配；`DataTransferLength >= 28 + Length`；`Length >= 48`；
`Size >= 48`、`Size <= Length`、`48 + PayloadLength <= Size`。任一失败按
`SRB_STATUS_INVALID_REQUEST`（前两项）或消息 `Status = STATUS_REVISION_MISMATCH`
完成。

应答：`ReturnCode` = NTSTATUS，`Length` = 响应消息大小，`DataTransferLength =
28 + 响应大小`，`SrbStatus = SRB_STATUS_SUCCESS`。响应消息写在请求缓冲的同一位置，
因此响应大小不得超过请求的 `Length`。

## 5. 两条传输路径

### 5.1 命令归属（以旧实现为准）

| 路径 | 命令 | 调用形态 |
| --- | --- | --- |
| KMDF 本地 | 1 QueryKmdfInfo、6 Heartbeat、27 PostEventSlot（翻成 28） | 不离开 KMDF |
| 同步 IOCTL（`IOCTL_SCSI_MINIPORT`，阻塞） | 2、3、4、5、7、25、30、31、34 | `ZwDeviceIoControlFile` + 事件，等完成 |
| 直连端点（`SubmitRoutine`） | 28、32、33 | 在提交者线程栈上直接调用 |

文档里“槽命令包含 25 和 34”的说法与实现不一致，见[待确认](#12-待确认)。

### 5.2 差异

| 维度 | 同步 IOCTL | 直连端点 |
| --- | --- | --- |
| 提交上下文 | 调用线程，PASSIVE，阻塞 | 调用线程，PASSIVE，非阻塞（可返回 PENDING） |
| 完成上下文 | 同一线程（`ZwWaitForSingleObject` 返回后） | 任意上下文，最高 DISPATCH |
| 缓冲有效期 | 调用期间 | 从提交到回调；READ_BATCH/WRITE_BATCH 的输出缓冲要活到批完成，POST_EVENT_SLOT 要活到事件交付 |
| 结果形态 | 响应消息原地写回；IOCTL 状态 = 命令状态 | 返回值 = 提交结果；最终状态由回调给出；数据写在 `KernelVa` |
| 错误码 | 会话/传输错误是 IOCTL 状态；命令错误同时在 `Header.Status` | 提交错误是返回值；命令错误是回调状态 |
| 超时 | 驱动等待无超时；SRB `Timeout` = 3600 秒是平台兜底 | 无超时；由关闭 sweep 收口 |
| 端点未注册 | 不适用 | `STATUS_DEVICE_NOT_READY`；关闭中 `STATUS_DELETE_PENDING` |

两条路径都要求会话 Active 且 `SessionId` 匹配；关闭开始后都拒绝新提交。

### 5.3 端点握手契约

`SubmitRoutine(MiniportContext, CompletionContext, Message, MessageSize, Token)`：

- 返回 `STATUS_PENDING`：miniport 保留了 `Token`，并会在之后**恰好一次**调用
  `CompletionRoutine(CompletionContext, Token, Status)`。
- 返回其他值：命令已在调用内结算，**不会**再有回调。
- `Message` 只在调用期间有效；延迟命令必须复制它需要的东西（旧 SCSI 只保存标量状态
  和 `KernelVa`）。
- **回调可以在 `SubmitRoutine` 返回之前运行**（miniport 在提交线程上就地交付，
  例如事件槽立即命中 latch、读批在登记时被判定为空闲）。此时 `SubmitRoutine`
  仍必须返回 `STATUS_PENDING`，调用方据此知道 token 被保留、不会有第二次回调。
- 回调参数里的 `Token` 必须原样回传；`Token == 0` 不是合法提交，miniport 返回
  `STATUS_INVALID_PARAMETER`。
- `CompletionContext` 由提交者命名，miniport 原样回传，不得解释。
- 完成例程可能运行在 DISPATCH：不得获取 WDF wait lock、不得触碰 pageable 内存。
- `DetachControl` 之后 miniport 不得再发起任何回调；KMDF 只在所有槽 owner 结清后才
  detach。

## 6. 数据面协议

### 6.1 公共规则

- 每个 target 独立维护 posted 读批、pending 读、posted 写批、pending 写和事件槽。
- 批的 owner 只完成一次：填满、冲刷、取消、拆除四者之一。
- 结果头写在 `KernelVa` 起始处；槽/事件从 `KernelVa + 结果头大小` 开始按固定步长排列。
- 驱动在完成 owner 之前必须先把结果头和槽/事件写完；应用在 owner 完成后才读缓冲。
- 应用在 owner 完成之前不得复用输出缓冲；`CancelSlot` 之后，已发出的槽对应的缓冲
  要等到最后一条 ack 才能复用。
- 所有 ack 先结算、再投新槽：同一请求里 ack 的载荷区与即将写入的新槽/事件共用一块
  输出缓冲，先结算保证旧载荷被读走之后才被覆盖。

### 6.2 READ_BATCH

请求体：`[YUMEDISK_READ_BATCH][AckCount × YUMEDISK_READ_BATCH_ACK]`。
输出缓冲：`[YUMEDISK_READ_BATCH_RESULT][SlotCount × YUMEDISK_READ_SLOT_EVENT][载荷区]`。

`YUMEDISK_READ_BATCH`（24 字节）：

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 8 | `KernelVa` | 输出缓冲基址；应用填 0，KMDF 填系统映射 |
| 8 | 4 | `Capacity` | 输出缓冲字节数；应用填 0，KMDF 填实际长度 |
| 12 | 4 | `AckCount` | 0..64 |
| 16 | 4 | `SlotCount` | 0..64；0 = 冲刷 |
| 20 | 4 | `GroupId` | 投递者分组；0 = 不分组（FIFO） |

`YUMEDISK_READ_BATCH_ACK`（32 字节）：

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 8 | `EventId` | 要结算的读事件，必须非 0 |
| 8 | 8 | `PayloadVa` | 非 0：数据已在该地址（应用媒体缓冲）；0：用 `PayloadOffset` |
| 16 | 4 | `PayloadOffset` | 相对 `KernelVa` 的偏移；仅 `PayloadVa == 0` 时有效 |
| 20 | 4 | `IoStatus` | 这笔读的结果（NTSTATUS 同宽） |
| 24 | 4 | `DataLength` | 数据字节数；必须等于该 fragment 的 `DataLength` |
| 28 | 4 | `Reserved0` | 0 |

`YUMEDISK_READ_BATCH_RESULT`（16 字节）：

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 4 | `EventCount` | 本批携带的事件数；最高位 `0x80000000` 是 IDLE 标志 |
| 4 | 4 | `AckFailureCount` | 本请求里被拒绝的 ack 数 |
| 8 | 4 | `AckFailureStatus` | 第一条失败状态 |
| 12 | 4 | `PendingReadCount` | 批完成时仍在等槽的读请求数 |

`YUMEDISK_READ_SLOT_EVENT`（32 字节）：

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 8 | `EventId` | 该读 fragment 的事件号，非 0、单调 |
| 8 | 4 | `TargetId` | 目标盘 |
| 12 | 4 | `Reserved0` | 0 |
| 16 | 8 | `Lba` | fragment 起始 LBA |
| 24 | 4 | `BlockCount` | fragment 扇区数 |
| 28 | 4 | `DataLength` | fragment 字节数 |

规则：

- 事件数组从 `KernelVa + 16` 开始，第 i 个事件在 `KernelVa + 16 + 32i`；事件按槽序
  连续写，`EventCount` 是有效事件数。
- 载荷区从 `KernelVa + 16 + 32 × SlotCount` 开始。注意这个下界用的是**本次请求的
  `SlotCount`**，不是上一次实际交付的事件数；应用按自己投的槽数留空间。
- `SlotCount == 0`：冲刷（结构注释写的是 `AckCount == 0 && SlotCount == 0`，旧实现
  对任何 `SlotCount == 0` 都按冲刷处理，携带的 ack 仍先结算；见[待确认](#12-待确认)）。
  该 target 所有 `NextSlot > 0` 的未满读批立即完成（`EventCount = NextSlot`、
  `PendingReadCount = 0`），一个事件都没填的批留在投递表里继续等读。命令同步返回
  `STATUS_SUCCESS`。
- `SlotCount > 0`：`TxId` 必须非 0；批以 `BatchId = TxId` 登记，`ResultVa = KernelVa`。
  `GroupId` 参与填批轮转：每轮从 `GroupId` 大于上次填过的组开始，给每个组各填一格，
  没有更大的组就回绕到最小的组；多个读 worker 的批因此都被推进，不会一个批先吃光
  全部读。登记后立即把 pending 读填进去；如果填完后再没有等待槽的读，
  该批立即以 `EventCount = NextSlot | FLAG_IDLE` 完成（`PendingReadCount = 0`）。
- 批完成（填满）时写 `EventCount = SlotCount`、`PendingReadCount = 完成时仍在等槽的
  读数`；`AckFailureCount` / `AckFailureStatus` 是提交时写的值，保持到完成。
- ack 校验与结算：
  - `EventId == 0` → 该条 `STATUS_INVALID_PARAMETER`；
  - `DataLength != 0` 且 `PayloadVa == 0` 时，`PayloadOffset` 必须 >= 载荷区下界、
    `<= Capacity`，且 `DataLength <= Capacity - PayloadOffset`；否则
    `STATUS_INVALID_PARAMETER`；
  - 在该 target 的 pending 读里按 `EventId` 找；找不到 → `STATUS_NOT_FOUND`
    （stale / cancelled / not found 都归入这一类，不致命）；
  - `IoStatus` 成功时：`DataLength` 必须等于该 fragment 的 `DataLength`，且
    `DataLength != 0` 时载荷地址必须非 0，否则 `STATUS_INVALID_PARAMETER`；
    然后从载荷地址把数据拷进原 SRB 的 `DataBuffer + ByteOffset`；
  - `IoStatus` 失败或上述校验失败：该 fragment 失败，同一个原始 READ 的**尚未发槽的
    兄弟 fragment** 一并失败完成；已发槽的兄弟仍等各自的 ack；原始 SRB 在最后一个
    fragment 完成时按第一条失败状态完成；
  - 单条 ack 失败只影响这条读，不把盘判死，也不让整条控制命令失败；
    失败数与第一条状态进 `AckFailureCount` / `AckFailureStatus`。
- 拷贝放在 `__try` 里；失效地址 → `STATUS_INVALID_USER_BUFFER`，失败该读。
- 完成状态：`STATUS_SUCCESS`、`STATUS_CANCELLED`（CancelSlot / 关闭）、
  `STATUS_DEVICE_NOT_CONNECTED`（删盘）、`STATUS_INVALID_USER_BUFFER`（缓冲失效）。

### 6.3 WRITE_BATCH

请求体：`[YUMEDISK_WRITE_BATCH][AckCount × YUMEDISK_WRITE_ACK_RANGE]`。
输出缓冲：`[YUMEDISK_WRITE_BATCH_RESULT][SlotCount × SlotCapacity]`。

`YUMEDISK_WRITE_BATCH`（32 字节）：

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 8 | `KernelVa` | 输出缓冲基址；应用填 0，KMDF 填系统映射 |
| 8 | 4 | `Capacity` | 输出缓冲字节数；应用填 0，KMDF 填实际长度 |
| 12 | 4 | `SlotCount` | 0..32；0 = 冲刷 |
| 16 | 4 | `SlotCapacity` | 每个槽的字节数（含 48 字节槽头）；`SlotCount > 0` 时必须 >= 48 |
| 20 | 4 | `GroupId` | 投递者分组；0 = 不分组 |
| 24 | 4 | `AckCount` | 0..64 |
| 28 | 4 | `Reserved2` | 0 |

`YUMEDISK_WRITE_BATCH_RESULT`（16 字节）：

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 4 | `FilledCount` | 本批携带数据的槽数；应用按它遍历 |
| 4 | 4 | `PendingWriteCount` | 批完成时仍在等槽的写请求数 |
| 8 | 4 | `AckFailureCount` | 本请求里被拒绝的 ack range 数 |
| 12 | 4 | `AckFailureStatus` | 第一条失败状态 |

槽布局：第 i 个槽在 `KernelVa + 16 + i × SlotCapacity`，从槽 0 起连续有效，
有效槽数 = `FilledCount`。

`YUMEDISK_WRITE_SLOT_HEADER`（槽头 48 字节，后面紧跟 fragment 数据）：

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 8 | `EventId` | 原始 WRITE 的事件号，非 0 |
| 8 | 4 | `Seq` | 该 WRITE 内的 fragment 序号，0 起 |
| 12 | 4 | `TotalSeq` | 该 WRITE 的 fragment 总数 |
| 16 | 4 | `TargetId` | 目标盘 |
| 20 | 4 | `Reserved0` | 0 |
| 24 | 8 | `Lba` | fragment 起始 LBA = 原始 LBA + `ByteOffsetInWrite / SectorSize` |
| 32 | 4 | `ByteOffsetInWrite` | fragment 在原始 WRITE 内的字节偏移 = `Seq × PayloadBytes` |
| 36 | 4 | `DataLength` | fragment 字节数 |
| 40 | 4 | `Flags` | 0 |
| 44 | 4 | `Reserved1` | 0 |
| 48 | — | `Data[]` | fragment 数据 |

`YUMEDISK_WRITE_ACK_RANGE`（48 字节）：

| 偏移 | 宽度 | 字段 | 含义 |
| --- | ---: | --- | --- |
| 0 | 8 | `EventId` | 原始 WRITE，必须非 0 |
| 8 | 4 | `SeqBase` | 起始 fragment 序号 |
| 12 | 4 | `SeqCount` | fragment 数，必须非 0 |
| 16 | 4 | `IoStatus` | 结果（NTSTATUS 同宽） |
| 20 | 4 | `Flags` | bit0 = DIRECT |
| 24 | 8 | `SourceVa` | DIRECT 时的源地址 |
| 32 | 8 | `MediaVa` | DIRECT 时的目的地址（应用媒体缓冲） |
| 40 | 4 | `DataLength` | DIRECT 时拷贝字节数 |
| 44 | 4 | `Reserved` | 0 |

规则：

- `SlotCapacity` 决定切片大小：`PayloadBytes = (SlotCapacity - 48)` 向下取整到
  `SectorSize` 的倍数；必须 > 0，否则 `STATUS_BUFFER_TOO_SMALL`。切片粒度在**每个写
  请求第一次被填槽时**由当时选中的批决定（`PayloadBytes` 为 0 时取该批容量），之后
  该请求固定不变；`TotalSeq = ceil(TotalBytes / PayloadBytes)`。
- 写槽由驱动填：它从 SRB 的 `DataBuffer` 取数据，写入槽头和数据区。应用只读。
- 批的槽选择：优先填“装得下这一片的最小容量”的已投批；同容量时优先已经动过的批；
  同一写请求选中一批后在填满它之前保持使用该批（不按片段重选），一笔写不会被稀释到
  多套小批里。批一直留在投递表里，直到填满、冲刷、取消或拆除。
- `SlotCount == 0`：冲刷。先结算 ack，再收回该 target 所有 `InFlight == 0` 的写批
  （含一个槽都没填的批，`FilledCount = NextSlot` 可能为 0），`InFlight != 0` 的批只置
  `FlushRequested`，由最后一个排水片段完成。收回与 `ResultStatus`/ack 失败字段都取
  批自己的值，冲刷不得覆盖。命令同步返回 `STATUS_SUCCESS`。
- `SlotCount > 0`：`TxId` 必须非 0；`16 + SlotCount × SlotCapacity <= Capacity`
  否则 `STATUS_BUFFER_TOO_SMALL`。批登记后立即排水；返回 `STATUS_PENDING`。
- 写请求完成条件：`AckedCount == TotalSeq`（或失败），且 `DirectCopiesPending == 0`，
  且 `DrainFragments == 0`。只有全部 seq 被 ack 才能完成原始 WRITE SRB。
- ack range 校验：
  - `EventId == 0`、`SeqCount == 0`、`SeqBase + SeqCount > MAXULONG` →
    `STATUS_INVALID_PARAMETER`；
  - 找不到写请求 → `STATUS_NOT_FOUND`；
  - `SeqBase + SeqCount > TotalSeq` 或 `> NextIssueSeq`（尚未发出的 seq）→
    `STATUS_INVALID_PARAMETER`；
  - range 内任一 bit 已经 ack 过（重复 ack）→ `STATUS_INVALID_PARAMETER`；
  - DIRECT 且 `IoStatus` 成功时：`SourceVa != 0`、`MediaVa != 0`、`DataLength != 0`
    且 `<= 1 MiB`，否则 `STATUS_INVALID_PARAMETER`。
  - 单项失败只计入 `AckFailureCount` / `AckFailureStatus`，不让整条命令失败。
- DIRECT 拷贝：
  - 只在锁内确认这是该 range 的第一次成功结算之后执行；重复/过期 ack 被拒绝，
    不会第二次改介质。
  - 拷贝在提交者线程、PASSIVE、锁外执行：`RtlCopyMemory(MediaVa, SourceVa,
    DataLength)`，用 `__try` 收口，失败按 `STATUS_INVALID_USER_BUFFER` 返回给该
    range（该 range 已记入位图，失败只改变返回状态）。
  - 应用必须保证 `SourceVa` 在携带该 ack 的 `WRITE_BATCH` 完成之前不被改动，并且
    在 DIRECT 写落地之前不对 `MediaVa` 范围持有读租约。
- `IoStatus` 失败的 range：写请求的 `FinalStatus` 置为该状态，请求离开
  `PendingWrites`；但 SRB 完成要等所有锁外拷贝和排水片段落地（否则向上层报失败后
  旧拷贝可能覆盖重试结果）。

### 6.4 事件槽（POST_EVENT_SLOT / SUBMIT_EVENT_SLOT）

- 每 target 一个槽位；KMDF 和 SCSI 各有一层“同一 target 只允许一个挂起槽”的检查。
- 事件交付时把 16 字节 `YUMEDISK_DISK_EVENT` 写到 `KernelVa`，不携带 payload。
- 没有挂起槽时，事件按 `EventKind` latch 在 target 上；下一次提交槽时立即交付。
- `StopPending` 的 `Flags` 是本次弹出 attempt：每次等待开始时
  `StopAttempt++`，写进事件；`AdoptStagingAck.Reserved` 必须回显同一个值。
- 交付顺序：StopPending 先于 TargetRemoved；两者互不覆盖。
- 实例校验：事件投递和结算都带 `Instance` 快照；target 被复用后，旧实例的事件
  直接丢弃，不会写到新盘上。

### 6.5 CANCEL_SLOT

见 3.8。补充：

- 取消的单位是“批”，键是 `TxId`（`SlotId`），不是单个槽。
- 取消不回收已经发给系统的 SRB，也不替它们生成 ack；它们由后续 ack 或
  remove/close sweep 结算。
- 取消后应用仍可继续对已发出的 `EventId` 回 ack；此时 `PayloadOffset` 仍相对同一块
  输出缓冲，因此这块缓冲在最后一条 ack 之前不得复用。

### 6.6 ADOPT_STAGING_ACK

见 3.15。补充：

- `Status == 0` 只表示应用已经把 staging 记录移入自己的缓冲；不代表写回远端完成。
- 驱动只接受当前等待窗口内、attempt 匹配的 ack；其他一律 `STATUS_INVALID_PARAMETER`，
  且不改变弹出状态。
- 接管失败时驱动撤掉尚未交付的 StopPending，清 `EjectPending`，下一次弹出重新取号。

## 7. 状态、身份与序号

### 7.1 会话状态与关闭

状态：`Invalid -> Active -> Closing -> Closed`。

- `Active`：接受所有命令。
- `Closing` / `Closed`：新命令一律失败，状态码 `STATUS_DELETE_PENDING`。
- `Invalid`（从未 Active）：`STATUS_DEVICE_NOT_READY`。
- 关闭入口只有两条：file cleanup（`EvtFileCleanup`）和 watchdog 超时。两者走同一条
  路径，用一次 CAS `Active -> Closing` 选出唯一 owner；后到者等 `CloseDoneEvent`
  直到 owner 确定完成（无超时）。
- owner 的顺序固定：
  1. runtime 置 Closing（新的 slot 准入返回 `STATUS_DELETE_PENDING`）；
  2. 发一次 `RemoveAllDisks | SESSION_CLOSE_FLAG`（不重发，结果原样返回）；
  3. 等 `InFlightRequestCount == 0`；
  4. 等 `PendingSlotCount == 0`；
  5. 停 runtime（等 `ActiveCount == 0`，释放池）；
  6. detach 端点；
  7. 关闭 miniport 句柄、解除 file object 引用；
  8. 置 `Closed`，signal `CloseDoneEvent`。
- 所有构建都无限等待：没有超时、没有 abandon、没有“失败返回”。owner 未结清时关闭
  线程永久阻塞，表现为硬挂（控制设备打不开、进程退不掉、关机卡住）。这是契约，
  不是缺陷。
- 关闭开始后拒绝新提交；target 先停用，再结算 pending SRB、事件槽和 posted 批。
- 唯一的 debug-only 检查是 SCSI sweep 末尾的残留断言：
  `KeBugCheckEx(0xE2, 'YDCS', target, residualMask)`，位定义：

| 位 | 含义 |
| ---: | --- |
| 0x01 | `PostedReadBatches` 非空 |
| 0x02 | `PendingReads` 非空 |
| 0x04 | `PendingReadCount != 0` |
| 0x10 | `PostedWriteBatches` 非空 |
| 0x20 | `PendingWrites` 非空 |
| 0x40 | `PendingWriteCount != 0` |

### 7.2 会话号

- KMDF 每个 file object 生成一个非 0 的 64 位会话号（时间戳 ^ 进程号），在打开成功
  后写入 `SessionId`。
- 应用请求里的 `SessionId` 被 KMDF 覆盖；SCSI 只认 KMDF 给的值。
- SCSI 的 `CurrentSessionId`：`AttachControl` 认领；关闭标志的 `RemoveAllDisks` 清零。
  其他命令在 `CurrentSessionId == 0` 时返回 `STATUS_DEVICE_NOT_READY`，不匹配时返回
  `STATUS_SHARING_VIOLATION`，请求里为 0 时返回 `STATUS_INVALID_PARAMETER`。
- `QueryScsiInfo` / `AttachControl` / `DetachControl` 不参与会话认领。

### 7.3 target 身份与实例号

- 每 target 一个 `Instance`（64 位），`CreateDisk` 成功进入 `Creating` 时递增；
  第一次 Create 后从 1 开始，0 永远不是有效实例。
- 异步操作在发起时取实例快照，结算时在 `InstanceLock` 内复查：
  - 事件投递 / 事件槽完成；
  - pending SRB 结算；
  - 弹出等待与 `EjectPending` 清理；
  - DIRECT ACK 拷贝屏障。
  实例不匹配时只完成自己持有的对象，不改新实例的队列、latch 和状态。
- `Instance == 0` 表示“不校验实例”，只用于 session close / bus reset 这类覆盖全部
  target 的路径。
- 生命周期：`Empty -> Creating -> Ready -> Removing -> Empty`。
  `Present == (State == Ready)`；`Removing == (State == Removing)`。
  旧实现里的 `Abandoned` 状态没有写入者（见[待确认](#12-待确认)）。
- `SystemConfirmed`：`CreateDisk` 时清 0；第一次成功 INQUIRY 或 PnP `StorStartDevice`
  时置 1（都在 `InstanceLock` 内）。PnP 移除通知不带实例号，只有 `Configured &&
  Ready && SystemConfirmed` 时才结算并交付 TargetRemoved；新实例还没被枚举时到达的
  移除通知被忽略。

### 7.4 EventId

- 适配器级 64 位计数器 `NextEventId`，`InterlockedIncrement64` 分配，第一个值是 1；
  **0 永远不是合法 EventId**。
- 分配点：
  - 每个读 fragment 一个 EventId（一个 READ SRB 按 `ReadSplitBytes` 拆成多个 fragment，
    每个 fragment 独立 EventId）；
  - 每个写请求一个 EventId（fragment 用 `Seq` 区分）；
  - 每个直写请求一个 `DirectSeq`（同一个计数器，只用于 flush/reset 水位，不出现在
    ack 里）。
- 不设清零点：`NextEventId` 在 adapter 生命周期内单调、永不重置（attach / close /
  target 复用都不清零）。新会话的编号天然大于所有旧编号，旧请求的迟到 ack 无法命中。
- 推论：EventId 在 adapter 生命周期内唯一。跨会话的旧 ack 靠“编号单调 + 关闭是全量
  sweep”排除，不引入代次键。
- 取号和入队必须在同一把 `WriteQueueLock` 临界区内完成：flush / 弹出 / reset 在同一
  把锁下取水位，先取号后入队会让水位包含一笔扫描还看不到的写。

### 7.5 Seq

- 写请求内 fragment 序号，0 起；`TotalSeq = ceil(TotalBytes / PayloadBytes)`。
- `(EventId, Seq)` 是写 fragment 的唯一键。
- `SeqBase + SeqCount` 必须同时 `<= TotalSeq` 和 `<= NextIssueSeq`（只允许 ack 已经
  发出的 fragment）。

### 7.6 flush 水位

- `SYNCHRONIZE CACHE`（单 target）：在该 target 的 `WriteQueueLock` 内取
  `Watermark = NextEventId` 快照，然后等：`PendingWrites` 里没有 `EventId <= Watermark`
  的写，且该 target 的媒体队列里没有 `Write && DirectSeq <= Watermark` 的请求。
- `SRB_FUNCTION_FLUSH`（全 target）：取全局水位，等所有 target 满足同一谓词。
- 预算 30 秒；到点按 `SRB_STATUS_ERROR` 完成。推进方是写结算路径和媒体 worker 的
  完成路径（在持有队列锁时 `SetEvent(FlushProgressEvent)`）。
- 持续写入不会拖住一次 flush：水位之后到达的写属于下一次。
- 弹出排空用同一谓词，预算 5 秒；水位在置 `EjectPending` 的同一个
  `WriteQueueLock` 临界区里取。
- 文件盘的映射页写回不发生在 flush 里；flush 只保证“写已交给应用/已拷进视图”。

### 7.7 reset / abort 的暂停与恢复

- 入口：
  - `SRB_FUNCTION_RESET_BUS`：始终总线级，覆盖全部 target，实例过滤为 0，一个全局
    水位；
  - `SRB_FUNCTION_ABORT_COMMAND` / `RESET_DEVICE` / `RESET_LOGICAL_UNIT`：必须携带
    合法的 BTL8 target 地址（Path=0、Lun=0、Target 0..254）；地址缺失或非法 →
    `SRB_STATUS_INVALID_REQUEST`，不取消任何 target。
- 顺序（单 target）：
  1. `InstanceLock -> WriteQueueLock` 内 `DirectWritePause++`，同一临界区取
     `PausedInstance` 和水位；
  2. 取消媒体队列：`Started == FALSE` 的摘除并在锁外完成；`Started == TRUE` 的置
     `Aborted`，worker 在锁页之后、拷贝之前复查并跳过；
  3. 取消路径再取一次 `Media.CopyLock`，保证已经进入闸门的那一笔先结束；
  4. 结算 pending 读/写和 posted 批（`STATUS_CANCELLED`）；
  5. `DirectWritePause--`（仅当实例号未变）。
- 总线 reset：先暂停全部 target，再取全局水位，然后逐个结算，最后成对恢复。
- DIRECT ACK 锁外拷贝不能从 DISPATCH 等：若还有 `EventId <= 水位` 且实例匹配的拷贝，
  reset SRB 保持 `SRB_STATUS_PENDING`，交给 PASSIVE flush worker 等拷贝归零后完成
  （成功或失败）；等待没有 deadline。
- `DirectWritePause > 0` 时新的批量写和直写都被拒绝（`STATUS_CANCELLED` → 入口映射成
  `ABORTED COMMAND`）。
- 复位期间 `EjectPending` 保持原值，不被 reset 清除。

### 7.8 弹出状态

- `EjectPending`：`START STOP UNIT(LoEj=1)` 进入排空/接管时置位；期间所有新写返回
  `SRB_STATUS_ERROR` + `CHECK CONDITION` + sense `ABORTED COMMAND`（不是 `NO_DEVICE`
  或 `BUSY`，避免 classpnp 摘设备或重试）。成功弹出后保留到 target 被移除或重置；
  失败时在完成 SRB 之前清除，允许重试。
- `NO_FLUSH=1`（CDB byte4 bit2）或 `IMMED=1`（byte1 bit0）：不排空、不接管，直接成功，
  但仍置 `EjectPending`，由系统随后的移除流程收尾。
- 弹出失败（排空 5 秒超时、接管 3 秒超时、ack 失败、target 已不是当前实例）→
  `SRB_STATUS_ERROR`，设备保留。

## 8. SRB 与 sense

### 8.1 SRB 入口分类

| `SrbFunction` | 处理 |
| --- | --- |
| `SRB_FUNCTION_STORAGE_REQUEST_BLOCK` 之外的 `Function` | `SRB_STATUS_INVALID_REQUEST` |
| `SRB_FUNCTION_EXECUTE_SCSI` | 地址/ExData 校验后进 CDB 分发 |
| `SRB_FUNCTION_IO_CONTROL` | 私有 miniport IOCTL |
| `SRB_FUNCTION_PNP` | adapter/unit PnP |
| `SRB_FUNCTION_FLUSH` | 全 target flush（30 秒） |
| `ABORT_COMMAND` / `RESET_DEVICE` / `RESET_LOGICAL_UNIT` / `RESET_BUS` | 取消/复位 |
| 其他 | `SRB_STATUS_INVALID_REQUEST` |

地址提取：`AddressOffset != 0 && < SrbLength`，`STOR_ADDRESS` 类型 `BTL8`、
`AddressLength` 正确、`Path == 0`、`Lun == 0`。缺失/非法地址不等于 target 0，也不等于
总线 reset。

ExData 提取：`NumSrbExData == 1`、`SrbExDataOffset != NULL`、`offset != 0 &&
< SrbLength`、`Type` 匹配（`SrbExDataTypeScsiCdb16` / `SrbExDataTypePnP`）。

### 8.2 CDB 分发

| CDB | 行为 |
| --- | --- |
| `REPORT LUNS` | 返回 LunListLength=8、Lun 0；缓冲 < 16 → `SRB_STATUS_DATA_OVERRUN` |
| `INQUIRY`（标准） | 36 字节：DirectAccess、Qualifier active、**RemovableMedia=TRUE**、CommandQueue=TRUE、Versions=0x05、版本描述符 0x0960/0x0060、VendorId `"Zightch"`、ProductId `"YumeDisk        "`、Revision `"1.0 "`；缓冲 < 36 → DATA_OVERRUN。首次成功时置 `SystemConfirmed`、设置队列深度 64、注册 async notification |
| `INQUIRY`（VPD 0x00） | supported pages：0x00、0xB1；缓冲不足 → DATA_OVERRUN |
| `INQUIRY`（VPD 0xB1） | block device characteristics，PageLength 0x3C，MediumRotationRate=1（非旋转）；< 8 字节 → DATA_OVERRUN |
| `READ CAPACITY(10)` | maxLba = `SectorCount-1`，>= 0xFFFFFFFF 时封顶；block size = `SectorSize`；< 8 字节 → DATA_OVERRUN |
| `READ CAPACITY(16)` | ServiceAction 必须是 0x10；返回 32 字节（`READ_CAPACITY_DATA_EX`），缓冲 >= 64 时返回 64 字节；保护位/LBPME/LBPRZ 全 0；< 32 字节 → DATA_OVERRUN |
| `TEST UNIT READY` | 只检查 UA latch |
| `REQUEST SENSE` | 有 UA 时返回 `UNIT ATTENTION / 0x28 / 0x00` 并清 latch；否则返回 0x70 + 长度；最多 18 字节 |
| `MODE SENSE(6)` / `MODE SENSE(10)` | caching page（0x08 或 0x3F）时返回 `WCE=0`，不置 FUA；只读盘置 device-specific 位 0x80；6 字节头 + 页 = 16 字节，10 字节头 + 页 = 20 字节；不足 → DATA_OVERRUN |
| `MODE SELECT(6)` / `MODE SELECT(10)` | 参数表请求 `WCE=1` → `CHECK CONDITION` + `ILLEGAL REQUEST` + ASC 0x26；否则成功（无动作） |
| `ALLOW MEDIUM REMOVAL` | 成功（无动作） |
| `START STOP UNIT` | LoEj=1 见 7.8；否则成功 |
| `SYNCHRONIZE CACHE` | 排入 flush worker，30 秒 |
| `VERIFY` / `VERIFY16` | 只检查 UA latch |
| `READ(6/10/12/16)` | 解析 LBA/块数，`块数 × SectorSize` 必须等于 `Srb->DataTransferLength`，否则 `INVALID_REQUEST` + `CHECK CONDITION`；UA 检查；有媒体视图则直通，否则进读队列 |
| `WRITE(6/10/12/16)` | 先拒绝 `EjectPending`（ABORTED COMMAND）、UA、只读（DATA PROTECT）；长度校验同上；有视图且 worker 就绪则直通，否则进写队列 |
| 其他 | `SRB_STATUS_INVALID_REQUEST` |

### 8.3 SRB 状态映射

`DiskCompleteScsiSrb(Status)`：

| NTSTATUS | SRB 状态 | SCSI 状态 | sense |
| --- | --- | --- | --- |
| 成功 | `SRB_STATUS_SUCCESS` | GOOD | 长度 0 |
| `STATUS_CANCELLED` | `SRB_STATUS_ABORTED` | CHECK CONDITION | HARDWARE ERROR（0x04） |
| `STATUS_MEDIA_WRITE_PROTECTED` | `SRB_STATUS_ERROR` | CHECK CONDITION | DATA PROTECT（0x07）/ ASC 0x27 / ASCQ 0x00 |
| `STATUS_DEVICE_DOES_NOT_EXIST` / `STATUS_DEVICE_NOT_CONNECTED` / `STATUS_NO_SUCH_DEVICE` / `STATUS_NOT_FOUND` | `SRB_STATUS_NO_DEVICE` | CHECK CONDITION | NOT READY（0x02） |
| `STATUS_BUFFER_TOO_SMALL` / `STATUS_INVALID_PARAMETER` / `STATUS_INVALID_DEVICE_REQUEST` | `SRB_STATUS_INVALID_REQUEST` | CHECK CONDITION | ILLEGAL REQUEST（0x05） |
| 其他 | `SRB_STATUS_ERROR` | CHECK CONDITION | HARDWARE ERROR（0x04） |

固定 sense 格式：byte0 = 0x70，byte2 = sense key，byte7 = `min(len,18) - 8`，
byte12 = ASC，byte13 = ASCQ；写入长度 = `min(SenseInfoBufferLength, 18)`。

专用 sense：

| 场景 | SRB 状态 | key / ASC / ASCQ |
| --- | --- | --- |
| 写只读盘 | `SRB_STATUS_ERROR` | 0x07 / 0x27 / 0x00 |
| 弹出等待期间写 | `SRB_STATUS_ERROR` | 0x0B / — / — |
| MODE SELECT 打开写缓存 | `SRB_STATUS_ERROR` | 0x05 / 0x26 / — |
| 数据已变化 UA | `SRB_STATUS_ERROR` | 0x06 / 0x28 / 0x00 |

### 8.4 完成规则与 IRQL

- 每笔 SRB 只完成一次；完成后所有权归端口驱动，不得再读写其字段或 `DataBuffer`。
- 交给队列/媒体 worker 的 SRB，入队前先把 `SrbStatus` 写成 `SRB_STATUS_PENDING`，
  入队函数用返回值表达所有权：成功 = 队列接管，调用方不得再完成；失败 = `SrbStatus`
  已是最终状态。调用方只按返回值决定是否上报，不回读 `SrbStatus`。
- 读/写请求对象各带归属签名和完成标志；重复完成只计数并丢弃，不能再进
  `DiskCompleteScsiSrb`（重复完成会让 StorPort 按控制器错误重试，严重时蓝屏）。
- 完成回调 IRQL：`HwStartIo` 路径为 DISPATCH；媒体 worker / 作业 worker / flush
  worker 为 PASSIVE；端点回调最高 DISPATCH。
- `StorPortNotification(RequestComplete)` 必须在锁外调用。

### 8.5 PnP 与设备能力

这些是系统侧可观察的行为，新实现必须一致：

- **INQUIRY 必须报 `RemovableMedia = TRUE`**：classpnp 只有把它认成可移动介质，才会把
  系统的弹出请求翻译成 `START STOP UNIT(LoEj=1)`；这是驱动感知“安全删除”的前提。
- **QueryCapabilities**（adapter 级和 unit 级同一套）：`Version =
  STOR_DEVICE_CAPABILITIES_EX_VERSION_1`、`Size` 填结构大小、`SilentInstall = 1`、
  `RawDeviceOK = 1`、`Removable = 1`、`SurpriseRemovalOK = 0`、`EjectSupported = 0`、
  `NoDisplayInUI = 0`；其余位 0。
  - `Removable = 1` 让 PnP 把 removal policy 抬到有序移除，`SafeRemovalRequired`
    为 True，任务栏出现“安全删除硬件”。
  - `EjectSupported = 0`：安全删除走 query-remove + remove，系统能对“卷正在使用中”
    返回 veto；声明该位会走 eject 介质语义，即使卷上还有打开的文件也照常弹出。
    `IOCTL_STORAGE_EJECT_MEDIA` 不依赖该位，仍会变成 `START STOP UNIT(LoEj=1)`。
- **unit 级 PnP**：
  - `StorStartDevice`：置 `SystemConfirmed = 1`（在 `InstanceLock` 内），成功；
  - `StorRemoveDevice` / `StorSurpriseRemoval` / `StorStopDevice`：该 target 有排着或
    正在跑的生命周期作业 → `SRB_STATUS_BUSY`（让端口驱动重试，不丢通知、不在
    `HwStartIo` 里等）；否则就地结算（完成在途 I/O 并交付 TargetRemoved），成功；
  - `StorQueryResourceRequirements` / `StorFilterResourceRequirements`：成功；
  - 其他：`SRB_STATUS_INVALID_REQUEST`。
- **`HwUnitControl`**：
  - 支持类型：`ScsiQuerySupportedUnitControlTypes`、`ScsiUnitQueryBusType`、
    `ScsiUnitRemove`、`ScsiUnitSurpriseRemoval`；
  - `ScsiUnitRemove` / `ScsiUnitSurpriseRemoval`：提交系统移除作业并在 PASSIVE 等它
    完成（同步回调不能返回 BUSY 让端口驱动重试），成功/失败映射成
    `ScsiUnitControlSuccess` / `ScsiUnitControlUnsuccessful`；
  - `ScsiUnitQueryBusType`：`BusTypeVirtual`；
  - 其他：`ScsiUnitControlNotSupported`。
- **`HwAdapterControl`**：支持 `ScsiQuerySupportedControlTypes`、`ScsiStopAdapter`、
  `ScsiRestartAdapter`、`ScsiAdapterPrepareForBusReScan`，其余
  `ScsiAdapterControlUnsuccessful`。
- **adapter 级 PnP**：`StorQueryCapabilities` 填能力；`StorRemoveDevice` /
  `StorSurpriseRemoval` / `StorStartDevice` / `StorStopDevice` /
  `StorQueryResourceRequirements` / `StorFilterResourceRequirements` 成功；
  其他 `SRB_STATUS_INVALID_REQUEST`。adapter 级请求由
  `SRB_PNP_FLAGS_ADAPTER_REQUEST` 区分，不需要 target 地址；unit 级请求必须带 BTL8
  地址。

## 9. 驱动对宿主的硬约束与已知坑

### 9.1 驱动假设宿主一定会做

| 假设 | 违反时驱动的行为 |
| --- | --- |
| 对每一个 posted 读槽回 ack（成功或失败） | 原始 READ SRB 永久 pending；该 target 的读队列积压；关闭时由 sweep 以取消完成 |
| 对每一个 posted 写 fragment 回 ack，覆盖所有 `Seq` | 原始 WRITE SRB 永不完成；flush 30 秒后失败；关闭/删盘时取消 |
| 读 ack 的 `DataLength` 等于 fragment 长度，`IoStatus` 如实 | 该读失败；同 SRB 未发槽的兄弟一起失败 |
| 写 ack 不重复、不越界、只 ack 已发出的 seq | 该 range 被拒并计入 `AckFailureCount`，SRB 不完成 |
| 收到 StopPending 后 3 秒内用同一 attempt 回 AdoptStagingAck | 弹出失败，设备保留；latch 被撤；下次弹出重新取号 |
| 事件槽的输出缓冲在请求完成前保持有效 | 驱动写入时缺页 → `STATUS_INVALID_USER_BUFFER`，事件丢失 |
| 批的输出缓冲在批完成前（含 RemoveDisk 返回后）保持有效 | 同上；写槽可能写到已复用/已释放的缓冲 |
| CancelSlot 之后，已发槽的缓冲在最后一条 ack 之前不复用 | 后续 ack 按 `PayloadOffset` 写回旧缓冲会踩到新数据 |
| 同一 target 同时只投一个事件槽 | 第二个 `STATUS_DEVICE_BUSY` |
| ack 里的载荷地址在 ack 提交时可用 | `__try` 捕获，按 `STATUS_INVALID_USER_BUFFER` 失败该笔 |
| 应用负责介质、staging、写回和持久化 | 驱动不追远端、不检查 ack 之后是否真正落盘 |
| `CreateDisk` 的 section 句柄在调用进程内有效，且 CreateDisk 返回前驱动已完成映射 | 句柄无效 → `STATUS_INVALID_HANDLE`；映射失败 → 建盘失败 |
| 应用保证 `SectorCount × SectorSize` 与 section 实际大小一致 | 视图小于请求 → `STATUS_INVALID_PARAMETER` |

### 9.2 已知坑（单列）

1. **不得对 ack 地址字段做 `ProbeFor*`。** 见 1.2。提交 `2c7822f1` 的教训：直连端点
   通过、产品路径全部失败。改这条契约必须先改文档并写清新的地址来源。
2. **`STATUS_DEVICE_BUSY` 是 warning，但 `NT_SUCCESS(STATUS_DEVICE_BUSY)` 为假**
   （`0x80000011` 的最高位是 1，`NT_SUCCESS` 只判 `>= 0`）。判断“端点被占用”
   “事件槽被占用”仍必须显式比较状态值，但理由不是“NT_SUCCESS 为真”。
3. **`Size` 是输入字段也是输出容量。** `QueryScsiInfo` 必须预置 `Size >= 60`；
   同步代理命令的输出缓冲必须 >= 请求的 `Size`。否则应用会拿到
   `STATUS_BUFFER_TOO_SMALL`，而不是“驱动没实现”。
4. **`SlotCount == 0` 是冲刷，`AckCount` 可以非 0。** 冲刷请求里携带的 ack 仍会先被
   结算；不要因为“SlotCount 为 0”就跳过 ack。
5. **`TxId == 0` 的批不能携带槽。** 校验会拒绝；`CancelSlot` 也无法定位它。
6. **EventId 0 是无效值。** 任何 ack 的 `EventId == 0` 都被拒。
7. **结果头必须先写、后完成 owner。** 应用在 owner 完成时读同一块缓冲；顺序反了会读到
   旧值。
8. **`RemoveDisk` 返回不等于所有写完成。** 仍有排水片段 / DIRECT 拷贝在跑；应用不能
   立刻复用 `WRITE_BATCH` 输出缓冲。
9. **`CancelSlot` 不完成 SRB。** 只 retire 批 owner；已发槽的 SRB 由后续 ack 或
   remove/close sweep 完成。
10. **`RemoveAllDisks` 的非关闭路径用 `STATUS_DEVICE_NOT_CONNECTED`，关闭路径用
    `STATUS_CANCELLED`。** 两者不能混用：关闭是“会话没了”，删盘是“设备没了”。
11. **flush 的 30 秒早于系统的约 240 秒。** 一个 40 秒能完成的 flush 会被驱动提前判
    失败；这是已知取舍（见 `docs/projects/driver/lifecycle-guarantees.md` §4.10），
    新实现若要改成按 `Srb->TimeOutValue` 推导，必须同步改契约。
12. **端点回调可能在 `SubmitRoutine` 返回之前到达。** 提交方必须用“token + 状态机”
    处理，不能假设“返回 PENDING 之前不会有回调”。
13. **关闭路径不许超时。** 所有构建无限等待；加回预算就是引入“owner 还在用缓冲、
    请求已经完成”的释放后使用路径。

## 10. 内核实现要点

这一节只写“必须怎么做”，不写旧代码的函数划分。每条都给出 API、IRQL 与上下文前提。

### 10.1 MDL 页交付（媒体视图直通）

1. `IoAllocateMdl(MediaBase + offset, DataLength, FALSE, FALSE, NULL)` 在 PASSIVE 媒体
   worker 里调用；`offset = Lba * SectorSize`，先校验
   `offset <= MediaSize && DataLength <= MediaSize - offset`。
2. `MmProbeAndLockPages(Mdl, KernelMode, Write ? IoModifyAccess : IoReadAccess)` 必须在
   PASSIVE（`IRQL <= APC_LEVEL`）；它会对可分页视图的缺页抛异常，必须用
   `__try/__except` 包住。锁失败时**只** `IoFreeMdl`，不能 `MmUnlockPages`。
3. 锁页之后、拷贝之前，在 PASSIVE 调
   `MmGetSystemAddressForMdlSafe(Mdl, NormalPagePriority)` 建立非分页系统映射。
   原 section 视图地址仍然可能是可分页地址，**不能在 DISPATCH 使用**。映射失败：
   `MmUnlockPages` + `IoFreeMdl`，按介质故障（`STATUS_IO_DEVICE_ERROR`）收口这一笔。
4. 拷贝在自旋锁（reset 的拷贝闸门）内、用第 3 步的系统映射完成；页已锁，不会缺页，
   不会调用任何 PASSIVE-only API。锁内不做分配、不等待。
5. 解锁/释放顺序：`MmUnlockPages(Mdl)` 然后 `IoFreeMdl(Mdl)`；只在锁页成功且映射
   建立之后执行。释放放在拷贝闸门之外、SRB 完成之前。
6. 拷贝完成后才 `StorPortNotification(RequestComplete)`；`DataBuffer` 在这之后不得再碰。

### 10.2 section 视图

1. `MmMapViewInSystemSpace(SectionObject, &Base, &Size)` 只能在 PASSIVE 调用（建盘作业
   worker）；`Size` 传入请求大小、返回实际大小。视图保持 pageable，建盘不 page-in
   整盘。
2. 视图字段（`MediaBase` / `MediaSize`）由一把短自旋锁保护；任何 IRQL 只做读取和
   清空。**摘视图 = 在锁内把字段清 0 并返回旧基址**，这一步任何 IRQL 都安全。
3. `MmUnmapViewInSystemSpace` 必须在 PASSIVE；**不能在 DISPATCH 调用**。摘下的视图
   挂到每盘的待释放链，由一个 PASSIVE work item 顺序处理：先
   `ExWaitForRundownProtectionRelease`，再 unmap，再
   `ExReInitializeRundownProtection`。
4. rundown：直通入口在任意 IRQL `ExAcquireRundownProtection`；SRB 完成时
   `ExReleaseRundownProtection`。摘视图后新的 acquire 失败，直通入口退回批量路径；
   这是预期行为，不是错误。
5. 同一盘最多一个释放 work item 在排队/运行；其余 detach 只挂链。adapter 卸载：
   先置 `Shutdown`（不再创建 worker、迟到的直写退回批量），等工作 item 收尾，再在
   PASSIVE 同步摘掉仍挂着的视图并排空待释放链。返回后不会再有迟到的 unmap。
6. 建盘复用 target 时：旧视图只摘不释放，交给 PASSIVE work item；新视图随后映射。
   映射成功但容量不足时，新视图同样进释放链，状态回 `Empty`。

### 10.3 SRB 与缓冲

1. `ConfigInfo->MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE`，因此
   `Srb->DataBuffer` 是 StorPort 建立的非分页系统映射，在 miniport 持有 SRB 期间
   任何 IRQL 可访问；`DataTransferLength` 是本次传输长度。
2. `SrbLength` / `SrbExDataOffset`：先校验 `NumSrbExData == 1`、
   `SrbExDataOffset != NULL`、`offset != 0 && offset < SrbLength`，再校验
   `exData->Type`；不要先解引用再校验。
3. `Srb->DataBuffer` 在 `StorPortNotification(RequestComplete)` 之后归端口驱动，
   不得再读写。任何延迟完成（作业 worker、flush worker、媒体 worker、端点回调）都
   必须把“谁还持有 SRB”记清楚，且只完成一次。
4. 直通 SRB 交给媒体队列后只有两方可以完成：媒体 worker（锁内标 `Started` 后锁外
   完成），或 reset/abort 的取消路径（只摘 `Started == FALSE` 的，锁外完成）。
   `Started == TRUE` 的请求即使 reset 到来也由 worker 结算。

### 10.4 直连端点与用户地址

1. 端点提交在 KMDF 的 IOCTL 线程上执行：PASSIVE、提交进程上下文。延迟命令的完成
   回调可能在任意上下文、最高 DISPATCH。
2. 批/事件输出缓冲（`KernelVa`）由 KMDF 用 `WdfRequestRetrieveOutputBuffer` 填成
   **内核系统映射**；SCSI 可能从 `HwStartIo`（DISPATCH、任意进程）往它写读事件，
   因此它必须在任意上下文可访问。直接调用 miniport 的测试客户端如果传用户地址，
   只能保证在自己的线程上下文里被填；驱动不为此提供额外保证。
3. ack 的载荷地址（`PayloadVa` / `SourceVa` / `MediaVa`）可能是提交进程的用户地址，
   只在结算该 ack 的线程（提交者、PASSIVE）解引用。
4. 非法地址用 `__try/__except` 收口成状态；**不得 `ProbeFor*`**（见 1.2）。
5. “页被换出”不等于“地址失效”：PASSIVE 上下文里的拷贝会由内存管理器调页；只有
   缺页无法解决时才由 `__try` 捕获。不要在提交路径上预先锁页用户缓冲。
6. `Message` 只在 `SubmitRoutine` 调用期间有效；延迟命令复制它需要的标量。

### 10.5 WDF 约束

1. `EvtFileCreate` / `EvtFileCleanup` / `EvtFileClose` 在 PASSIVE 调用；设备执行级别
   设为 Passive，`EvtIoDeviceControl` 也在 PASSIVE。
2. 设备独占：`WdfDeviceInitSetExclusive(TRUE)`；同一时刻只允许一个 file object。
3. `METHOD_OUT_DIRECT` 上 `WdfRequestRetrieveOutputBuffer` 返回输出 MDL 的系统映射；
   `WdfRequestRetrieveInputBuffer` 返回输入缓冲的系统副本。两者在请求完成前有效。
4. file object context 与 file object 同生命周期；timer 以 file object 为父对象，
   `WdfTimerStop(timer, FALSE)` 不等待正在运行的回调；清理路径用关闭选举
   （`CloseDoneEvent`）而不是等定时器。
5. PnP 通知注销用 `IoUnregisterPlugPlayNotificationEx`：非 Ex 版本不同步，回调可能在
   返回之后仍在运行，device context 被删除后会踩已释放内存；Ex 版本保证返回后不再有
   回调。
6. `WdfRequestCompleteWithInformation` 在 miniport 不再写输出缓冲之后调用（见 9.2
   第 7 条）；完成信息：READ_BATCH / WRITE_BATCH = 输出缓冲长度，SubmitEventSlot = 16。
7. 设备 cleanup 时撤销 friendly-name 通知并清空待写名字。

### 10.6 StorPort 约束

| 回调 | IRQL | 约束 |
| --- | --- | --- |
| `HwStorFindAdapter` | PASSIVE | 设置 `MaximumTransferLength = 1 MiB`、`NumberOfPhysicalBreaks = 0x200`、`SrbType = STORAGE_REQUEST_BLOCK`、`MapBuffers = ALL`、`TaggedQueuing`、`MultipleRequestPerLu`、`AutoRequestSense`、`CachesData = FALSE`、`VirtualDevice = TRUE` |
| `HwStorInitialize` | PASSIVE | 初始化锁、事件、worker；不建每盘线程（255 个 target） |
| `HwStorStartIo` | DISPATCH / DIRQL | **不得等待**；每笔 SRB 必须被完成（就地或交给队列/worker）；返回 TRUE |
| `HwStorResetBus` | DISPATCH | 不得等待；无法在 DISPATCH 完成的 DIRECT 拷贝屏障返回 FALSE（复位未完成） |
| `HwStorAdapterControl` | PASSIVE | 不等待、不做重活；查询支持类型 + Stop/Restart/PrepareForBusReScan 直接成功 |
| `HwStorUnitControl` | PASSIVE | `ScsiUnitRemove` / `ScsiUnitSurpriseRemoval` 提交作业并同步等完成（等的是驱动自己的 worker） |
| `HwStorFreeAdapterResources` | PASSIVE | 先停作业 worker，再停媒体 worker、flush worker，结算全部 pending，最后在 PASSIVE 收尾视图释放 |

端口驱动在 `HwFreeAdapterResources` 开始后不再投递新的 `HwStartIo`；停止路径依赖这条
契约，不再靠无锁的线程句柄去猜。

### 10.7 锁与 IRQL 的硬规则

1. 自旋锁内禁止：等待、`IoCallDriver`、完成 SRB / WDFREQUEST、分配释放、任何只能在
   PASSIVE 调用的 API（`MmProbeAndLockPages`、`MmMapViewInSystemSpace`、
   `MmUnmapViewInSystemSpace`、`Zw*`、`PsCreateSystemThread`、无限
   `KeWaitForSingleObject`）。
2. 固定锁顺序：
   - `InstanceLock -> ReadQueueLock / WriteQueueLock / EventSlot.Lock`；
   - `WriteQueueLock -> Media.QueueLock`；
   - `FlushLock -> InstanceLock -> WriteQueueLock`；
   - `Media.CopyLock`、`BufferLock`、`PendingMediaLock` 各自独立，不与上述嵌套。
3. 拷贝闸门（`Media.CopyLock`）是唯一允许在自旋锁内做大块拷贝的例外：页已锁、不会
   缺页、长度有上界（适配器最大传输 1 MiB），且它必须与 reset 串行。若改成 PASSIVE
   闸门，reset 的取消路径（`HwStartIo` / `HwResetBus`，DISPATCH）将无法等待它。
4. 等待一律在 PASSIVE；事件先清、再检查谓词、再带剩余预算等待，避免丢唤醒。唯一
   允许的有限等待是协议预算：flush 30 秒、弹出排空 5 秒、接管 3 秒；其余（关闭排空、
   DIRECT 拷贝屏障、worker join、卸载）都是无限等待。
5. 每个等待只有一个推进方，且推进方不在等第三方：
   - 作业执行：自己的 worker；
   - 读写 ack：应用；
   - flush 排空：写结算路径 / 媒体 worker 的完成路径；
   - 弹出接管：应用回 ack；
   - DIRECT 拷贝屏障：驱动自己的拷贝结束点；
   - 关闭排空：自己的完成路径。
6. 模块只计数、不根据计数做决定；生命周期变化只有一个决策点（作业 worker / 控制器）。

### 10.8 与第 11 节的关系

构建与打包的硬性要求（源文件清单、INF、DriverVer、签名、sln）见第 11 节。

## 11. 构建与打包

### 11.1 解决方案与工程

- 每个组件一个 `.sln`（VS17 格式 12.00），一个工程；4 个配置：
  `Debug|x64`、`Release|x64`、`Debug|ARM64`、`Release|ARM64`；每个配置都有
  `.ActiveCfg`、`.Build.0`、`.Deploy.0`。
- 工程 GUID：KMDF `{22D8F4E4-CAB9-6421-9EBB-C11CF689E557}`，
  SCSI `{73A31FFD-7F02-9233-1D5A-5E4BCEAB6D0D}`；解决方案 GUID 各自独立。
- 公共设置：`PlatformToolset = WindowsKernelModeDriver10.0`、`TargetVersion =
  Windows10`、`ConfigurationType = Driver`、`/utf-8`（源文件按 UTF-8 保存）、
  `DriverSign/FileDigestAlgorithm = sha256`、Release|x64 设 `Inf2CatUseLocalTime =
  true`、导入 `..\..\shared\YumeDriverSelfSign.targets`。
- KMDF：`DriverType = KMDF`、`DriverTargetPlatform = Universal`、链接
  `wdmsec.lib`；Debug 定义 `DBG`。
- SCSI：`DriverType = WDM`、链接 `storport.lib`；Debug 禁用警告 4996
  （`ExQueueWorkItem` / `ExInitializeWorkItem` 是有意使用）。
- 每个 `.inf` 的 `<Inf>` 项都带 `<TimeStamp>$(YumeDriverComponentVersion)</TimeStamp>`。

### 11.2 源文件清单

重写可以调整文件划分，但工程必须包含全部翻译单元，且不允许拆成静态库/多个工程。
旧实现的文件集合（按职责）：

- KMDF：`control/file.c`、`control/ioctl.c`、`control/media/section.c`、
  `core/memory.c`、`device/device.c`、`device/friendly_name.c`、`driver/main.c`、
  `session/session.c`、`transport/runtime.c`、`transport/miniport/miniport.c`、
  `transport/slot/slot.c`。
- SCSI：`adapter/adapter.c`、`control/control.c`、`core/job.c`、`core/memory.c`、
  `core/protocol.c`、`driver/main.c`、`media/worker.c`、`queue/event/event.c`、
  `queue/lifecycle/lifecycle.c`、`queue/lifecycle/target/state.c`、
  `queue/lifecycle/target/pending.c`、`queue/lifecycle/direct_copy/watermark.c`、
  `queue/lifecycle/direct_copy/barrier.c`、`queue/lifecycle/flush/drain.c`、
  `queue/lifecycle/flush/stop.c`、`queue/lifecycle/flush/runner.c`、`queue/queue.c`、
  `queue/read/batch.c`、`queue/read/read.c`、`queue/slot/slot.c`、`queue/write/write.c`、
  `queue/write/request/request.c`、`queue/write/batch/posted.c`、
  `queue/write/batch/fill.c`、`queue/write/batch/flush.c`、`queue/write/ack/settle.c`、
  `scsi/commands.c`、`scsi/helpers.c`、`scsi/scsi.c`、`scsi/sense.c`。
- 两个工程共享 `windows/shared/yumedisk_proto.h`（相对路径 `..\..\..\shared\`）。

### 11.3 INF

| INF | Class / ClassGuid | 硬件 ID | 服务 |
| --- | --- | --- | --- |
| `YumeDiskKMDF.inf` | System / `{4d36e97d-e325-11ce-bfc1-08002be10318}` | `Root\YumeDiskKMDF` | `YumeDiskKMDF`，`KmdfLibraryVersion = $KMDFVERSION$` |
| `YumeDiskSCSI.inf` | SCSIAdapter / `{4D36E97B-E325-11CE-BFC1-08002BE10318}` | `Root\YumeDiskSCSI` | `YumeDiskSCSI` |
| `YumeDiskDisk.inf` | DiskDrive / `{4D36E967-E325-11CE-BFC1-08002BE10318}` | `SCSI\Disk_ZightchYumeDisk________` | `Include = disk.inf`，`Needs = disk_install.NT` 和 `disk_install.NT.Services` |

- 三者都 `DefaultDestDir = 13`（KMDF/SCSI）或 `12`（磁盘策略包），
  `PnpLockdown = 1`，各自一个 `.cat`。
- `YumeDiskDisk.inf` 在 `[YumeDiskDisk_Install.NT.HW]` 写
  `HKR,,"RemovalPolicy",0x00010001,0x3`（ExpectSurpriseRemoval，即“快速删除”）；
  硬件 ID 必须与 INQUIRY 的 VendorId + ProductId 对应（8 + 16 字符，空格变下划线）。
- KMDF/SCSI 的 `[Version] DriverVer` 在源文件里留空，由 StampInf 在构建时写。

### 11.4 DriverVer 规则

- 版本位 = `YUMEDISK_COMPONENT_VERSION_BE`（从 `yumedisk_proto.h` 解析成
  `A.B.C.D`）；日期位 = 构建时的本地日期。工程通过 `<Inf><TimeStamp>` 把版本位固定，
  避免 StampInf 默认把 `时.分.秒.毫秒` 写进版本位。
- 版本号只有一个来源：`windows/shared/yumedisk_proto.h`。SCSI / KMDF / 安装包不得各自
  维护数字。解析失败时在 `StampInf` 之前直接报错。
- **任何行为变化都必须递增 `YUMEDISK_COMPONENT_VERSION_BE`**：包版本低于或等于已安装
  版本时，`pnputil /add-driver ... /install` 不会更新 DriverStore，安装会停在设备安装
  阶段（2026-11-18 的实测）；`devtidy install` 也可能只 stage 不重绑。
- 日期位不得晚于构建机的当前日期，否则 Inf2Cat 报
  “DriverVer set to a date in the future”（2026-12-05 的实测，UTC/本地日期偏差也会
  触发）。
- 设备管理器显示的“驱动程序版本”就是 `DriverVer` 的版本位，必须与 `VersionBe` 一致。

### 11.5 签名

- 开发构建由 `windows/shared/YumeDriverSelfSign.targets` 自动调用
  `YumeDriverSelfSign.ps1`：
  - `SignBinary`：在 `DriverTestSign` / `DriverProductionSign` 之后，对
    `$(TargetPath)` 先 `signtool remove /s`，再
    `signtool sign /ph /fd sha256 /sha1 <thumbprint>`；
  - `FinalizePackage`：在 `PackageTestSign` / `PackageProductionSign` 之后，对包目录里
    每个 `.cat` 签名（不重签 `.sys`）。
- 默认主题 `CN=YumeDisk Driver Certificate`；证书路径
  `windows/YumeDiskCert/driver/YumeDiskDriver.cer`，私钥在 `CurrentUser\My`；
  证书由 `New-YumeDiskDriverCert.ps1` 生成。`SkipPackageVerification` 默认 true。
- 发行打包走 `windows/setup/build.ps1`：最终 `.sys` 定稿 → Inf2Cat 生成 `.cat` →
  用证书库私钥签 `.cat`；不要用测试自签证覆盖第三方已签的 `.sys`，也不要只换 `.sys`
  沿用旧 `.cat`。签名脚本只用于本机自测。
- Windows Driver Policy 进入强制模式后，自签/旧交叉签名的驱动会在加载时被拦
  （Code 39 / 0xC000026C / 事件 3077）；开发机用
  `windows/shared/Remove-WindowsDriverPolicy.ps1` 临时解除，发行必须 WHQL/attestation。

### 11.6 构建命令

```text
msbuild windows\YumeDiskKMDF\YumeDiskKMDF.sln /t:Rebuild /p:Configuration=Release /p:Platform=x64 /p:ApiValidator_Enable=false
msbuild windows\YumeDiskSCSI\YumeDiskSCSI.sln /t:Rebuild /p:Configuration=Release /p:Platform=x64 /p:ApiValidator_Enable=false
```

需要 VS2026 + WDK 10.0.28000.0；KMDF 工程必须关闭 ApiValidator，否则找不到 WDK 28000
的任务 DLL。

## 12. 已定与未定

本节原为"待确认"，现在给出结论。**标"已定"的按结论实现；标"未定"的不要自己拍板。**

| # | 事项 | 结论 | 依据 |
| --- | --- | --- | --- |
| 1 | `CancelSlot` 传输路径 | **已定**：只走同步 IOCTL，端点不提供 25 | 两条路径只由"谁发起"决定；这是应用发起的控制动作 |
| 2 | `AdoptStagingAck` 传输路径 | **已定**：只走同步 IOCTL | 同上 |
| 3 | `READ_BATCH` 冲刷判定 | **已定**：任何 `SlotCount == 0` 都按冲刷处理，携带的 ack 先结算 | 槽为空时没有后续可发，请求本该收口 |
| 4 | `DetachRoutine` 字段 | **已定**：不使用、不回调；共享头保留字段，驱动恒填 0 | 端点撤销已经是一条命令，不需要第二条路径 |
| 5 | 命令 30/31 的应用入口 | **已定**：仅内部，App 转发返回 `STATUS_INVALID_DEVICE_REQUEST` | 允许转发会让应用借 `AttachControl` 清掉关闭闸门、认领会话，绕过关闭语义 |
| 6 | `RemoveDisk` 的 TargetId 来源 | **已定**：`Header.TargetId` 必须等于 payload 的 `TargetId`，不等返回 `INVALID_PARAMETER` | 参数不一致就是非法请求，原子受理的前提 |
| 7 | `KernelVa` 的上下文 | **已定**：KMDF 在转发前（PASSIVE）填**输出 MDL 的系统映射**；SCSI 当系统地址用，可在任意上下文写 | SCSI 的读槽/写槽/事件写入不发生在提交线程，唯一可行解 |
| 8 | 自旋锁内的大块拷贝 | **已定**：禁止。旧实现里 `CopyLock` 包 1 MiB 拷贝的"例外"作废；reset 用 `PendingDrains/PendingCopies/PendingMedia` 计数屏障 | 自旋锁内不做 PASSIVE 调用、不做批量拷贝 |
| 9 | `YumeTargetAbandoned` | **已定**：不实现 | 没有写入者；卸载走会话终止 |
| 10 | 会话号可能为 0 | **未定**（KMDF 侧）：生成时保证非 0 | 0 被当作"无会话" |
| 11 | EventId 的代次 | **已定**：adapter 生命周期内**单调、永不重置**（attach/close 不清零），跨会话天然不串号；不引入代次编码 | 重置才会导致新会话编号与旧请求重合 |
| 12 | 读 ack 的零长度 | **已定**：允许 `DataLength == 0`；此时不解引用 `PayloadVa` | 零长度读合法；不解引用就没有地址风险 |
| 13 | READ/WRITE 的部分传输 | **已定**：长度不等即 `INVALID_REQUEST`，不支持部分传输 | 系统不下发部分传输；支持它是另一个话题 |
| 14 | flush 的 30 秒 | **未定**：暂保留 30 秒 | 系统耐心约 240 秒（`TimeOutValue × 4`），后续按 `Srb->TimeOutValue` 推导 |

## 13. 计数与自检清单

- 命令：15 个命令号（12 个 App→KMDF、2 个 KMDF→SCSI 专用、1 个内部 28）。
- IOCTL：2 个面（KMDF 公共 `IOCTL_YUMEDISK_APP_COMMAND`；SCSI 私有
  `IOCTL_SCSI_MINIPORT` + 控制码 0x8001 + 签名 `YMDISK1`）。
- 结构体：20 个（`YUMEDISK_HEADER`、`MESSAGE`、`KMDF_INFO`、`SCSI_INFO`、
  `CREATE_DISK`、`REMOVE_DISK`、`EVENT_SLOT_DESCRIPTOR`、`SUBMIT_EVENT_SLOT`、
  `CANCEL_SLOT`、`READ_SLOT_EVENT`、`READ_BATCH`、`READ_BATCH_ACK`、
  `READ_BATCH_RESULT`、`WRITE_SLOT_HEADER`、`WRITE_BATCH`、`WRITE_BATCH_RESULT`、
  `WRITE_ACK_RANGE`、`DISK_EVENT`、`ADOPT_STAGING_ACK`、`CONTROL_ENDPOINT`）。

新实现最容易漏掉的三处契约：

1. **完成时机**：miniport 不再写输出缓冲之后，KMDF 才能完成 WDFREQUEST；批量结果和
   事件写在应用缓冲里，`CancelSlot` 只 retire 批 owner，已发槽的缓冲要等最后一条 ack。
   漏掉这条就是释放后使用 / 数据踩踏。
2. **ack 地址字段不做 `ProbeFor*`、不判断地址空间**：`KernelVa` 是 KMDF 的系统映射，
   `PayloadVa` / `SourceVa` / `MediaVa` 是提交进程的用户地址；只在结算 ack 的线程、
   PASSIVE 解引用，用 `__try` 收口。`2c7822f1` 已经证明违反它的后果。
3. **EventId / Instance / 水位的配套语义**：EventId 是适配器级单调（attach/close 清零），
   Instance 只用于异步结算归属，flush/reset 的水位必须与取号在同一把 `WriteQueueLock`
   内取。漏掉任一条都会出现“旧 ack 命中新请求”或“flush 提前判排空”。
