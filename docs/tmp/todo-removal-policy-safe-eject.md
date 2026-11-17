# 磁盘移除策略与安全弹出 TODO

本 TODO 定义每个 yumedisk target 的设备移除策略页、安全弹出、系统弹出感知三项工作。
核心约定：从 SCSI 出去的请求，应用接收并回了 ack，该 SRB 即完成，不追远端；远端越界、
写失败、掉线等情况不做全链路保证（见
[`docs/protocols/driver-app/io-lifecycle.md`](../protocols/driver-app/io-lifecycle.md)）。
“安全弹出”只表示把 Windows 侧尚未写下的脏块交给应用，之后由应用处理。

当前实现和开发执行同时遵循：

- [`docs/development/development-principles.md`](../development/development-principles.md)
- [`docs/development/runtime-structure.md`](../development/runtime-structure.md)
- [`docs/development/workflow.md`](../development/workflow.md)
- [`docs/development/joint-debugging-environment.md`](../development/joint-debugging-environment.md)
- [`docs/protocols/driver-app/concurrency.md`](../protocols/driver-app/concurrency.md)
- [`docs/protocols/driver-app/io-lifecycle.md`](../protocols/driver-app/io-lifecycle.md)
- [`docs/validation/Windows驱动问题排查笔记.md`](../validation/Windows驱动问题排查笔记.md) §3.12
- [`docs/progress/README.md`](../progress/README.md)

## 1. 目标要求

1. 每个 target 在设备管理器里出现「策略」页，提供“更好的性能 / 快速删除”和
   “启用设备上的写入缓存”，选择结果在重启后保持。
2. 安全弹出：把 Windows 文件系统缓存中尚未写下的脏块交给应用；不等待远端。
   应用 ack 即 SRB 完成，这条现有语义不变。
3. 应用发起拔出，有两条候选路线：路线 A 通过 `YumeDiskKMDF` 提供的命令，
   路线 B 由应用直接调用 `CM_Request_Device_Eject`；E2 对比后只保留一条。
   在物理控制台交互会话下不需要管理员权限。
4. 用户在资源管理器或任务栏弹出时，应用自动从“已挂载”回到“未挂载”。
5. 拔出被系统拒绝时（例如“磁盘正在使用中”），把系统给出的拒绝结果返回给应用；
   不自行扫描卷是否被占用。资源管理器发起的弹出由系统自己拒绝，应用不做处理。
6. 拔出等待有超时兜底，超时后不再走正常路径，直接停用 target，即现有的冷拔路径。
   路线 A 的看门狗在 KMDF，路线 B 的在应用侧。
7. 不做：逐写远端确认、flush 时的远端确认、FUA 支持、远端错误到 SCSI 的回传。

验收：

| 项 | 判据 |
| --- | --- |
| 策略页 | 每个 target 出现「策略」页；“启用设备上的写入缓存”不可勾选（WCE=0）；“快速删除”为默认并保持 |
| 安全弹出 | 写 1 GB 后经应用发起、资源管理器弹出等路径拔出，重挂载后文件哈希一致（前提是应用按自身策略把缓存交给远端） |
| flush 范围 | 拔出流程中应用侧不出现新的网络事务；断网时 `FlushFileBuffers` 仍成功 |
| 权限 | 物理控制台交互会话下，非管理员发起拔出成功（两条路线分别验证） |
| 性能 | 写路径吞吐与改造前差异在测量噪声内；正常写入过程中 flush 次数为 0 |
| 系统弹出 | 资源管理器/任务栏弹出后，应用在无人工操作下回到未挂载 |
| 系统拒绝 | 卷上有打开的文件时发起拔出：返回拒绝结果，磁盘保持已挂载，应用状态不变 |
| 超时兜底 | 拔出请求在超时内没有结果：target 被强制停用，应用按数据可能丢失处理并提示 |

## 2. 当前现状

**策略页缺失**

- `DiskHandleModeSense` 只返回 mode header，没有任何 mode page
  （`windows/YumeDiskSCSI/YumeDiskSCSI/scsi/scsi.c` 的 `DiskHandleModeSense`）。
  classpnp 的 `ClasspWriteCacheProperty` 因此得到 `WriteCacheEnabled = Unknown`，
  设备管理器的「策略」页不显示（`storage/class/classpnp/src/utils.c:1191`）。
- `INQUIRY.RemovableMedia = FALSE`（`scsi.c:310`）；`STOR_DEVICE_CAPABILITIES_EX`
  只填 `SilentInstall` / `RawDeviceOK`（`adapter/adapter.c:73`）。
  本机实测 `DEVPKEY_Device_RemovalPolicy = 1`（`RemovalPolicyExpectNoRemoval`），
  所以“快速删除 / 更好的性能”单选也不会出现。
- `docs/validation/Windows驱动问题排查笔记.md` §3.12 的记录：`INQUIRY.RemovableMedia = TRUE`
  会让系统走软盘语义并压低吞吐，不能重新打开。

**flush 缺失**

- `SCSIOP_SYNCHRONIZE_CACHE` 空实现（`scsi.c` 的 `SCSIOP_SYNCHRONIZE_CACHE` 分支）；
  `MODE SELECT`、`START STOP UNIT`、`PREVENT/ALLOW MEDIUM REMOVAL`、unit 级 PnP
  都未处理（`adapter/adapter.c` 的 `DiskHandlePnpRequest` 直接放过）。
- miniport 不处理 `SRB_FUNCTION_FLUSH`，落到 `SRB_STATUS_INVALID_REQUEST`
  （`adapter/adapter.c` 的 `DiskStartStorageRequest`）。
- `disk.sys` 只在 `DEV_WRITE_CACHE` 置位时才先发 `SYNCHRONIZE CACHE`
  （`storage/class/disk/src/disk.c:1389`）；当前设备没有 caching page，该标志不置位，
  系统不会进入 flush 路径。
- 写请求的完成依赖应用 ack：`DiskSettleWriteAckRange` 用 bitmap 记录 seq，
  `AckedCount == TotalSeq` 时完成 SRB（`queue/write/write.c`）。

**移除路径**

- `YumeDiskCommandRemoveDisk` 直接停用 target、把在途 I/O 以
  `STATUS_DEVICE_NOT_CONNECTED` 失败完成，再发 `BusChangeDetected`
  （`control/control.c` 的 `DiskHandleRemoveDisk`）。这是冷拔，文件系统没有 flush 机会。
- 应用侧 `eject_local_disk` 先 `AkRemoveDisk` 再 `drop(media)`
  （`windows/tauri-client/src-tauri/src/backend/disk_service/mount.rs`）。
- “缓存中”徽标只覆盖 `cache_busy || pending_write_fragments > 0`
  （`windows/tauri-client/src-tauri/src/backend/disk_service/activity.rs`），
  不包含 Windows 文件系统缓存中的脏页。这是“等徽标消失后拔盘仍丢数据”的原因之一。

**已核对的系统行为**

- `IOCTL_STORAGE_SET_HOTPLUG_INFO`：`DeviceHotplug` 非零时注册表 removal policy
  置为 `ExpectSurpriseRemoval`，所有层级的缓存关闭。
- Windows 10 1809 起外置设备默认“快速删除”，含义是设备缓存和 Windows 写缓存同时关闭。
- `IoRequestDeviceEject` 用于通知 PnP 某个子设备的弹出键被按下，PnP 先发
  `IRP_MN_QUERY_REMOVE_DEVICE`（卷管理器在此 flush 卷），成功后再移除；`EjectSupported`
  只决定之后是否再发 `IRP_MN_EJECT`。
- `IoRequestDeviceEject` 返回 `VOID`，没有同步状态，失败是异步的；内核通过
  `IoRegisterPlugPlayNotification(EventCategoryTargetDeviceChange)` 观察
  `GUID_TARGET_DEVICE_REMOVE_COMPLETE` / `GUID_TARGET_DEVICE_REMOVE_CANCELLED`。
- 具体的 veto 原因（`PNP_VETO_TYPE`、`CR_REMOVE_VETOED`、veto name）只有用户态
  `CM_Request_Device_Eject` 返回，内核路径拿不到。
- `CM_Request_Device_Eject` 同步返回 `CR_*` 错误码；非 dock 设备时，调用进程不在
  交互会话或不在物理控制台会话才需要 `SeLoadDriverPrivilege`；dock 设备需要
  `SeUndockPrivilege`。函数先检查线程令牌里的 INTERACTIVE（S-1-5-4），再转给
  `CM_Query_And_Remove_SubTreeW`；服务进程直接调用后者可跳过交互检查。
- 社区记录：对不可移除的子设备节点调用会返回 `CR_REMOVE_VETOED` +
  `PNP_VetoIllegalDeviceRequest`，需要调用在可移除的设备节点上。
- StorPort 没有“请求移除设备”的通知类型；`BusChangeDetected` 只触发总线重扫。

## 3. 工作内容

按执行顺序排列，首项为当前优先动作。

1. **实验确认（vm_win11）**
   - E1：在 `DiskFillQueryCapabilities` 中分别打开 `Removable` / `SurpriseRemovalOK` /
     `HotPluggable` / `EjectSupported` 的组合，记录 `DEVPKEY_Device_RemovalPolicy`、
     `DEVPKEY_Device_SafeRemovalRequired` 和策略页单选的实际结果，确定要设置的位。
   - E2：拒绝处理的两条路径对比。同一台 VM、同一占用场景（卷上保留打开的句柄）各跑多次：
     - (a) 内核：KMDF 调用 `IoRequestDeviceEject`，用 `IoRegisterPlugPlayNotification`
       观察完成/取消；
     - (b) 应用：直接调用 `CM_Request_Device_Eject`（服务进程场景再测
       `CM_Query_And_Remove_SubTreeW`）。
     记录：是否稳定返回拒绝、拿到什么错误码和 veto 类型、是否需要管理员、从发起到
     结果的耗时、是否需要额外等待和状态机。对比后只保留一条。
   - E3：分别在资源管理器右键弹出、任务栏“安全删除”时记录驱动收到的
     `START STOP UNIT` / `PREVENT/ALLOW` / unit 级 PnP 动作。
2. **flush 语义**
   - 新增 `DiskWaitTargetWritesAcked(target)`：等到该 target 的
     `PendingWriteCount == 0`，带超时。
   - `SCSIOP_SYNCHRONIZE_CACHE` 和 `SRB_FUNCTION_FLUSH` 走该函数，超时以失败完成 SRB。
   - 不新增协议命令，不在 flush 中访问网络。
3. **caching page 与策略页**
   - 实现 `MODE SENSE(0x08)`：报 `WriteCacheEnable = 0`、不置
     `MODE_DSP_FUA_SUPPORTED`；`MODE SELECT(0x15/0x55)` 对 WCE=1 的请求返回
     ILLEGAL REQUEST，设备写缓存由 SCSI 侧锁死。
   - classpnp 在 WCE=0 时把 `WriteCacheChangeable` 置为 `WriteCacheNotChangeable`，
     设备管理器的“启用设备上的写入缓存”不可勾选。
   - 按 E1 结论设置 `STOR_DEVICE_CAPABILITIES_EX`，使「策略」页和单选出现；默认策略
     定为“快速删除”，目标是把系统侧固定为无缓存写穿，用户不需要改系统设置。
   - 系统写穿不要求应用关闭客户端缓存；两层语义互相独立，见
     [`docs/overview/project-scope.md`](../overview/project-scope.md) §3.7。
4. **拔出命令（两条候选路线，E2 后二选一）**
   - 路线 A（内核）：在现有控制通道（`IOCTL_YUMEDISK_APP_COMMAND`）新增
     `EjectTarget { target_id }`；KMDF 用 `IOCTL_SCSI_GET_ADDRESS` 在
     `\Device\HarddiskN\DR0` 中匹配 target，调用 `IoRequestDeviceEject`，用
     `IoRegisterPlugPlayNotification(EventCategoryTargetDeviceChange)` 观察
     `GUID_TARGET_DEVICE_REMOVE_COMPLETE` / `GUID_TARGET_DEVICE_REMOVE_CANCELLED`。
     该路线需要每个 target 的状态机
     （`Active → Ejecting → Removed / Rejected / Forced`，`Rejected` 回到 `Active`）
     和看门狗；超时后走现有 `YumeDiskCommandRemoveDisk` 路径停用 target。
   - 路线 B（应用）：应用直接调用 `CM_Request_Device_Eject`，同步拿到
     `CR_REMOVE_VETOED` / `PNP_VETO_TYPE` / veto name；不需要内核命令、通知等待和
     状态机。服务进程或非控制台会话调用 `CM_Query_And_Remove_SubTreeW`。
   - 两条路线共用同一套设备侧收尾：移除完成后把 target 标记为 inactive；收到 unit 级
     `StorRemoveDevice` 时同样置 inactive，避免总线重扫后 LUN 再次出现。
5. **系统弹出感知**
   - 处理 `SCSIOP_START_STOP_UNIT`（LoEj=1）、`SCSIOP_PREVENT_ALLOW_MEDIUM_REMOVAL`、
     unit 级 `StorRemoveDevice` / `StorSurpriseRemoval` / `StorStopDevice`。
   - 新增事件 `TargetEjected { target, reason }` 和 `TargetEjectRejected { target, status }`，
     走现有 notice/event 通道。
   - 资源管理器弹出被系统拒绝时不发事件，应用状态不变。
6. **应用侧流程重排**
   - 拔出流程改为：发起拔出（路线 A 或 B）→ 按结果处理：
     正常完成走 `TargetEjected`，系统拒绝走 `TargetEjectRejected`（保持已挂载），
     看门狗强制走 `TargetEjected { reason = forced }`（提示可能丢数据）。
   - 移除完成后按自身策略把 staging 和缓存处理完，再释放 media。
   - `AkRemoveDisk` 只在系统移除完成后调用；排队中的写不能在移除前被静默丢弃。
   - 缓存刷远端失败时显式上报，不当作成功。
7. **归档与文档**
   - 完成后把语义边界、实验结论和验收结果写入 `docs/progress/`；
     语义边界同步到 `docs/protocols/driver-app/io-lifecycle.md`。

## 4. 实现细节

**flush**

- 完成条件只看 `disk->Queue.PendingWriteCount == 0`。请求在
  `DiskSettleWriteAckRange` 中全部 seq 确认后才从 `PendingWrites`
  移除并递减计数，因此该计数为 0 等价于“该 target 已接收的写全部被应用 ack”。
- 未满批由应用在空闲窗口发零槽 `WRITE_BATCH` 触发 `DiskFlushWriteBatches` 收掉
  （`windows/AppKernel/src/disk/write/worker/worker.c` 的等待超时分支），
  最后几笔 ack 由独立 `WRITE_ACK_BATCH` 补上。
- 超时直接失败完成 SRB；不做重试，不做远端探测。
- 断网不影响该路径：ack 在应用 staging 阶段生成，与网络无关。

**caching page**

- `MODE SENSE(0x08)` 返回：`PageCode = 0x08`、`PageLength`、`WriteCacheEnable = 0`、
  `ReadDisableCache` 按只读状态、其余字段置 0；`MODE PARAMETER HEADER` 的
  `DeviceSpecificParameter` 不置 `MODE_DSP_FUA_SUPPORTED`。
- `MODE SELECT(0x15/0x55)` 对 WCE=1 的请求返回 ILLEGAL REQUEST，不复用参数头更改位；
  设备写缓存由 SCSI 侧决定，不接受用户打开。
- WCE=0 时 classpnp 把 `WriteCacheChangeable` 置为 `WriteCacheNotChangeable`
  （`classpnp/src/utils.c` 的 `ClasspWriteCacheProperty`），策略页的写缓存勾选框变灰。
- 系统因此不持有脏数据。这不要求应用关闭客户端缓存：设备写缓存和控制写缓存是两层，
  见 [`docs/overview/project-scope.md`](../overview/project-scope.md) §3.7。
- 由于 `DEV_WRITE_CACHE` 不置位，`disk.sys` 不会在 flush 边界发 `SYNCHRONIZE CACHE`；
  上一节的等待逻辑保留，用于策略被改成有缓存时以及其它来源的 flush 请求。

**设备能力**

- 只调整 `STOR_DEVICE_CAPABILITIES_EX`，不打开 `INQUIRY.RemovableMedia`。
- E1 实测：`Removable` 让 removal policy 变成有序（2）、`SafeRemovalRequired=True`；
  `SurpriseRemovalOK` 只改 capability，不改变 policy。产品目标是默认“快速删除”，
  对应 policy 3，需要继续实验设备实例注册表的 `RemovalPolicy` 或挂载后的
  `IOCTL_STORAGE_SET_HOTPLUG_INFO(DeviceHotplug=1)`。
- 策略页的“快速删除”由 classpnp 写入 `Device Parameters\Classpnp\UserRemovalPolicy`；
  classpnp 只在默认 policy 是有序或意外移除时才采纳该值（`classpnp/src/class.c` 的
  `ClasspInitializeHotplugInfo`），因此默认 policy 必须先抬到有序或意外移除。
- 卷层没有设备可设置的“强制写穿”位，用户仍可在策略页改回“更好的性能”。要锁死这一层
  只能加磁盘类过滤驱动，代价和风险单独评估，本轮不做。

**拔出路线 A（内核）**

- 命令入口沿用现有控制设备的 ACL，不引入额外权限检查，不要求管理员。
- target 到磁盘的映射：枚举 `\Device\HarddiskN\DR0`，发 `IOCTL_SCSI_GET_ADDRESS`，
  `TargetId` 相同即匹配。应用同时传入自己已知的磁盘号时，KMDF 以 SCSI 地址为准做校验。
- 结果观察：`IoRequestDeviceEject` 返回 `VOID`，不能从调用本身得到结果；在发起前用
  `IoRegisterPlugPlayNotification(EventCategoryTargetDeviceChange)` 注册该磁盘的
  target device change 通知，用 `GUID_TARGET_DEVICE_REMOVE_COMPLETE` 判定完成，
  用 `GUID_TARGET_DEVICE_REMOVE_CANCELLED` 判定系统拒绝。
- 拒绝判定只来自系统的 query-remove 结果，不扫描卷上有无打开句柄。内核路径拿不到
  `PNP_VETO_TYPE` 和 `CR_REMOVE_VETOED`；对外返回一个固定状态（如 `EJECT_REJECTED`），
  由应用显示与系统一致的占用提示。
- 看门狗：从发起 `IoRequestDeviceEject` 到收到上述两个通知之一计超时。超时后不再等待
  query-remove，直接走现有 `YumeDiskCommandRemoveDisk` 路径：停用 target、把在途
  I/O 以 `STATUS_DEVICE_NOT_CONNECTED` 失败完成、发 `BusChangeDetected`；
  结果以 `TargetEjected { reason = forced }` 通知应用。
- 正常完成后再置 inactive；收到 unit 级 `StorRemoveDevice` 时同样置 inactive，
  避免总线重扫后 LUN 再次出现。E2 确认移除后是否能收到 `StorRemoveDevice`；
  收不到时轮询磁盘设备对象是否消失。
- 回退路径只在 E2 证明 `IoRequestDeviceEject` 不可用时实现：KMDF 枚举该盘的所有卷，
  `FSCTL_LOCK_VOLUME` + `FSCTL_DISMOUNT_VOLUME`，再走 flush 和 deactivate。

**拔出路线 B（应用层）**

- 应用拿磁盘的 device instance ID，调用 `CM_Request_Device_Eject`，同步读取
  `CR_*` 返回值和 `PNP_VETO_TYPE` / veto name；设备节点必须是可移除的那个
  （社区记录：对不可移除子节点调用会得到 `PNP_VetoIllegalDeviceRequest`）。
- 进程在物理控制台交互会话时不需要额外管理员权限；服务进程或非控制台会话
  （例如部分远程会话）需要 `SeLoadDriverPrivilege`。E2 记录这两种场景的实测结果。
- 服务进程直接调用 `CM_Query_And_Remove_SubTreeW`，跳过
  `CM_Request_Device_Eject` 的 INTERACTIVE 令牌检查。
- 这条路线不需要 KMDF 命令、通知注册、等待事件和 target 状态机；应用拿到返回值后
  直接分流：成功等待 unit 级移除事件，失败按 veto 类型提示占用。
- 看门狗只作为应用侧兜底：超过等待上限收不到 unit 级移除事件时，调用现有
  `AkRemoveDisk` 路径强制停用 target。

**系统弹出**

- `SCSIOP_START_STOP_UNIT` LoEj=1：先等 `PendingWriteCount == 0`，再把介质标记为不存在，
  对 `TEST UNIT READY` / `READ CAPACITY` 返回无介质，并发出 `TargetEjected`。
- `SCSIOP_PREVENT_ALLOW_MEDIUM_REMOVAL`：记录锁定状态；锁定时拒绝弹出。
- unit 级 PnP：`StorRemoveDevice` / `StorSurpriseRemoval` / `StorStopDevice` 置 target
  inactive，并带 reason 发出 `TargetEjected`；驱动卸载和会话关闭也会走到这里，
  reason 要区分，应用不能一律按用户弹出处理。

**应用侧**

- 收到 `TargetEjected` 后不再调用 `AkRemoveDisk`（设备已被系统移除），直接进入
  释放流程；释放前把 staging 记录提交进 media，并按现有策略处理客户端缓存。
- 缓存仍为脏且刷远端失败时，保留诊断信息并提示用户，不能静默丢弃。
- “缓存中”徽标的含义不变：只表示应用侧还有未完成的数据；内核 flush 只负责把
  Windows 侧脏块送到应用。

## 5. 测试工作

- **实验记录**：E1 的能力位组合、E2 两条拒绝路径的对比结果、E3 的三个弹出入口，
  逐项写入 `docs/progress/`。E2 的对比至少覆盖：交互会话、服务/非控制台会话、
  卷上有打开句柄、无占用四种场景，记录错误码、veto 类型、耗时和是否需要管理员。
- **flush**：
  - 人为延迟应用 ack，`FlushFileBuffers` 耗时随之变长；
  - 断网时 `FlushFileBuffers` 仍成功，应用侧 `pending_write_fragments` / `cache_busy`
    如实反映数据位置；
  - 抓取协议日志，确认 flush 不产生新的网络消息。
- **数据完整性**：写 1 GB 后分别经 (a) 立即拔 (b) 等徽标消失后拔 (c) 应用发起的
  拔出命令（路线 A 或 B）(d) 资源管理器弹出 (e) 断网 五条路径拔出，重挂载后比对
  哈希。期望统一为“数据已交给应用”，不要求“已在远端”。
- **策略页**：每个 target 出现「策略」页；切换写入缓存后驱动收到 `MODE SELECT`；
  重启后设置保持；快速删除下 `DEVPKEY_Device_RemovalPolicy` 与单选状态一致。
- **权限与失败路径**：
  - 非管理员调用拔出命令（两条路线分别验证）；
  - 在卷上保留打开的句柄后发起拔出：返回系统拒绝状态，磁盘仍为已挂载，
    应用状态不变；路线 B 同时校验 `PNP_VETO_TYPE` 与提示文案对应；
  - 资源管理器弹出被系统拒绝时：系统自己提示，应用不产生事件、不改状态；
  - 路线 A 下人为卡住 query-remove（例如测试驱动 veto）：看门狗超时后 target 被
    强制停用，应用收到 `TargetEjected { reason = forced }` 并按数据可能丢失处理；
  - 会话断开时 flush 超时并失败完成 SRB。
- **性能**：改造前后顺序/随机写吞吐与延迟对比，差异在测量噪声内；正常写入过程中
  flush 次数为 0。
- **回归**：现有 mount/unmount、disk_service 和驱动侧测试全量通过。

**调试手段（vm_win11 内核调试）**

- 优先从 VM 内部拿数据：用 `vm_win11` 的 `terminal_start` / `terminal_write` /
  `terminal_read` 起 pwsh 会话，直接运行 `Get-WinEvent`、`Get-PnpDevice`、
  `Get-PnpDeviceProperty`、驱动调试计数查询和文件读写计时。已验证：能起会话、
  执行命令并拿到 stdout。
- WinDbg 只作兜底，用于执行流、栈、寄存器和崩溃现场：
  - 定位：`localhost-uia` 的 `ui_list_windows` 按标题含 `WinDbg` 找窗口；连接端口是
    `\\.\pipe\com_1`，115200，VM 主机名 `TEST`。WinDbg 关闭后用
    `C:\Windows Kits\10\Debuggers\x64\windbg.exe -k "com:port=\\.\pipe\com_1,baud=115200,pipe"`
    重新连接。
  - 读输出：优先取文本。命令窗口是一个 `RICHEDIT50W` 子窗口：
    `EnumChildWindows` 找到它，`WM_GETTEXTLENGTH`（`0x000E`）取长度，
    `WM_GETTEXT`（`0x000D`）取全文，写到主机临时文件后用 Read / Grep 处理。
    已实测一次读到 3 万多字符。
  - 只发 `< WM_USER` 的窗口消息。`EM_*`（`>= WM_USER`）不跨进程编组，传指针会让
    WinDbg 在 `MSFTEDIT.DLL` 里崩溃（本轮已经踩过一次），不要再用。
  - 暂停：`ui_invoke` 工具栏的 `Break (Ctrl+Break)` 按钮，已实测能中断到
    `nt!DbgBreakPointWithStatus`。
  - 命令输入：`AppActivate` 后发 `Alt+1`（Command 窗口），再用
    `WScript.Shell.SendKeys` 发送命令并回车；已实测 `.echo` 能执行并读回。
    目标在运行状态时命令窗口不接受输入，必须先 Break。
  - 不要重复注入同一条命令：无焦点时 `WM_CHAR` 会排队，和 SendKeys 的内容拼成
    一行重复执行。
  - 长期日志：在 WinDbg 里执行 `.logopen /t <主机路径>`，之后直接读该文件；
    输出量大或跨多次断点保留时用这种方式。
  - 截图只在文本读不出来时作兜底（例如 UIA 状态、面板渲染异常），不作为常规手段。
- 分工：能在 VM 内拿到的（PnP 属性、事件日志、驱动计数、文件计时）不从 WinDbg 走；
  WinDbg 只处理必须看内核执行现场的问题。
- 时序注意：断点会冻结整个 VM，flush 和拔出实验里不要在写入过程中随意中断，
  先完成测量再取现场。

## 6. 开发原则

本轮逐条遵循 [`docs/development/development-principles.md`](../development/development-principles.md)，
每条只写落到本轮的具体约束：

- **1. 极简核心**：flush 复用现有 bitmap ack 和 `PendingWriteCount`，不新增协议命令、
  不新增客户端 flush 接口；拔出按 E2 结果只保留一条路线，优先选不需要通知等待和
  状态机的那条；强制停用复用现有 `YumeDiskCommandRemoveDisk` 路径，不另写冷拔实现。
- **2. 激进更新**：应用侧拔出流程直接替换为选定路线的流程，
  删除 `eject_local_disk` 里“先 `AkRemoveDisk` 再 `drop(media)`”的旧顺序，
  不保留两套拔出流程。
- **3. 单一来源**：路线 A 下 target 生命周期状态只在驱动侧维护一份
  （`Active → Ejecting → Removed / Rejected / Forced`），应用只消费事件；
  路线 B 下拔出结果只由应用从 `CM_Request_Device_Eject` 的返回值读取，
  驱动只处理 unit 级移除通知。两条路线都不复制对方的状态。
- **4. 边界检查**：路线 A 在 KMDF 命令入口校验 target 合法性、是否已挂载、
  状态机是否允许拔出；路线 B 在调用前校验设备实例是可移除节点。两条路线的拒绝判定
  都只采用系统 query-remove 的结果，不自行扫描句柄。
- **5. 结构重构与层次依赖**：flush 放在 `queue/write/`，设备能力与 unit PnP 放在
  `adapter/`，SCSI 命令处理放在 `scsi/`，路线 A 的 KMDF 命令放在 `control/`；
  target 状态机单独成组件文件，不把新逻辑平铺进现有大文件。
- **6. 删除优先**：E2 未选中的路线不实现、不保留脚手架；E2 失败才实现回退路径；
  实验确认不了的能力位不保留开关；旧拔出流程在替换完成后删除，不留在原处。
- **7. 测试覆盖**：每条新路径同时覆盖成功、系统拒绝、看门狗超时和会话断开四类输入；
  覆盖“系统弹出与应用发起同时发生”的状态竞争。
- **8. 文档跟随实现**：语义边界写入 `docs/protocols/driver-app/io-lifecycle.md`，
  实验结论和验收结果写入 `docs/progress/`，待办中不保留已完成项。
- **9. 语言风格**：事件名、状态名、SCSI 命令名保留英文；文档沿用 `target`、`SRB`、
  `staging`、`ack` 等现有术语；按 `docs/rules/documentation-rules.md` 的用词对照表
  检查新增段落。

本轮附加约束（不属于仓库开发原则）：SRB 跟踪止于应用 ack，flush 不访问远端，
不实现逐写远端确认；三处系统行为（能力位、`IoRequestDeviceEject`、弹出入口）先实验
再接线。
