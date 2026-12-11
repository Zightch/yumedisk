# 每盘独立 SCSI 子适配器（KMDF 总线 + 单单元 adapter）

## 目标要求

1. 每块盘独占一个 SCSI 子适配器。多盘并发时每盘保持自己的单盘速率：4K 页读每盘约 58k IOPS，4K 槽读每盘约 58k（参考双 adapter 原型的 117–127k 合计）。
2. AppKernel 公开 API 不变：会话级 TargetId 语义、CreateDisk/RemoveDisk/ReadBatch/WriteBatch 的公开参数都不变。驱动内部建盘载荷增加一个显式路径模式位（由 PageDelivery 映射），该结构尚未发布，版本仍是 0.1.2.2。本轮按单会话（控制设备 exclusive）实现，不引入多会话。
3. 运行期不调用 SetupAPI、不查驱动包、不要求重启、不被外部进程占用挡住。不预置设备：无盘时设备管理器不出现子适配器。
4. 建盘与拆盘失败都能回到"什么都没发生"；子设备的创建、启动、删除只发生在 KMDF 内部，失败不留子设备。
5. 清理只有两条路径：安全弹出（系统 START STOP UNIT）与冷拔（其余全部）。不再有第三条。
6. 盘数不设固定预置上限，只受协议与机器资源限制。
7. 适配器/总线不设 friendly name：SCSI 子适配器显示名由 INF DeviceDesc 决定为 "Yume Disk 控制器"，KMDF 为 "Yume Disk 总线"。磁盘对象的友好名称由应用通过 `CreateDisk.FriendlyName` 给出，KMDF 在磁盘接口到达时写到磁盘 PDO 的 `DEVPKEY_Device_FriendlyName`；匹配用磁盘 PDO 的父实例（子适配器 `id + generation`）。没应用名字时才回退到 INQUIRY 的 vendor/product（+ "SCSI <type> Device"）。
7. 每块盘在建盘时确定路径模式（页/槽），StartIo 只按这个只读模式分支，不在每个 I/O 上尝试页路径、失败再退槽。

## 当前现状

- 单 adapter 双盘 4K 页读（本机 VM，发布版 0.1.2.2）：单盘 51–58k，双盘各约 19k，合计 38–41k。
- alpha6.2 页读同环境 1/2/4 盘：60.2k；29.8k × 2 = 59.7k；14.0k × 4 = 56.4k。单个 adapter 的 4K 总容量约 56–60k，多盘平摊，总量不随盘数增长。
- 双 adapter 槽读原型（临时第二实例）：每盘 58–63k，合计 117–127k。页盘与物理 NVMe 并发时互不影响，不同 adapter 之间没有共享完成路径。
- 当前 KMDF 每会话只绑定一个 adapter：`ControlMiniportOpen` 取第一个签名与版本匹配的 storport 接口；控制设备是 exclusive。
- 当前一个 adapter 的建盘、拆盘、系统弹出都由同一个控制器作业队列串行执行；SCSI 每个 adapter 支持多 target（`YD_MAX_TARGETS=255`），页与槽数据面都按 TargetId 在 adapter 内区分。
- 槽提交已经是直接调用：KMDF 把应用的消息缓冲交给 miniport 的 submit routine，miniport 完成回调时 KMDF 直接完成应用那个请求，没有第二层 IRP。
- alpha6.2 的页 I/O 每笔只做：rundown 保护、锁内快照 base/size、锁外 4K 拷贝、`StorPortNotification(RequestComplete)`。我们的页 I/O 还有请求分配、PASSIVE media worker、每 I/O MDL、adapter 级 EventId 原子和 FlushProgress 事件。

## 工作内容

按执行顺序（本轮为干净重写：SCSI 与 KMDF 的源文件已清空，只保留工程文件与 INF，按下列条目从零实现）：

1. KMDF 子设备管理：动态子设备列表，子设备描述携带盘 id；创建与删除、等子适配器主动上报启动结果、启动失败或上报失败时回滚；无盘时列表中没有任何子设备。子设备必须设置 DeviceID（`WdfPdoInitAssignDeviceID`），否则 PnP 不建节点；报告子设备要在设备启动后（`EvtDevicePrepareHardware` 入队 work item 或在首个命令上下文），扫描回调与 `EvtDeviceAdd` 内添加都不枚举；KMDF 发起的移除调用 `WdfChildListUpdateChildDescriptionAsMissing`。启动成功由 miniport 在 `HwInitialize` 末尾向总线发 `IOCTL_YUMEDISK_ADAPTER_STATE` 上报（带 storport FDO 与组件版本），KMDF 用上报里的物理 PDO 匹配盘行后 settle，不枚举 storport 接口、不轮询启动。PDO 创建之后到子适配器上报之前，KMDF 不做任何承诺：不读 devnode 状态（`DEVPKEY_Device_DevNodeStatus` / `ProblemCode` 也不碰）、不处理驱动签名/加载失败/禁用/重启等外部因素、不设超时、不重试；没有上报就一直等。驱动问题属于外部不可控因素，交给用户自己解决。
2. SCSI 单单元改造：驱动入口即存在 bus0/target0/lun0，删除多 target 表、TargetId 解析、REPORT LUNS 多单元和建单元任务；新增 ConfigureUnit（媒体到达）、RemoveUnit（冷拔）、UnitWatch（KMDF 挂起、miniport 在单元停止时完成的异步槽）。
3. 路径模式：建盘载荷增加显式模式位（位 0 = Page，由 PageDelivery 映射）。页路径校验 section 类型、读写权限与长度；槽路径不解析 section、不校验、不拒绝，转发 ConfigureUnit 时把 MediaSection 置 0，只等投槽批。多给的 section 不校验，正常创建。ConfigureUnit 把模式交给 miniport，单元存成只读 u8；StartIo 只按模式分支，页盘不再逐 I/O 尝试页路径或回退槽。页路径下投来的槽批仍受理并按 idle 返回，不拒绝、不报错。
4. 每盘上下文与 Phase：`Starting → Ready → Stopping → Removing`，外加安全弹出预算耗尽后的 `EjectPending`；按盘独立，不设全局作业队列；落地拒绝矩阵（见实现细节）。
5. 建盘事务：校验 → 分配盘 id → 创建子设备 → 等启动上报 → Attach → ConfigureUnit → 挂 UnitWatch → 回应用成功；任一步失败按回滚顺序撤销。
6. 冷拔路径：RemoveDisk、会话关闭、surprise removal、驱动卸载。miniport 关门、取消全部在飞读写与槽、停单元、通知总线变化，报 stopped；KMDF 标记子设备缺失，移除完成后回 RemoveDisk 的应答。
7. 安全弹出路径：系统 START STOP UNIT。压住系统 SRB、双向关门、排空读写与媒体、投 StopPending（带 attempt）、等 AdoptStagingAck（5+3 秒预算）、成功后完成系统 SRB、停单元、报 stopped；KMDF 生成 TargetRemoved 并删子设备。
8. 路由与数据面：转发 miniport 消息时把 `Header.TargetId` 改写为 0；盘事件（`YUMEDISK_DISK_EVENT`）交付前把 TargetId 改写回会话盘 id；ConfigureUnit 携带 `AppTargetId`，miniport 写进读槽事件与写槽头，应用侧按自己的 TargetId 校验。ReadBatch/WriteBatch 按盘转发到对应子适配器的 submit routine。批格式、槽、AIMD、页交付都不动。
9. 事件通道：StopPending 由 miniport 产生；TargetRemoved 改由 KMDF 生成（安全弹出在单元停止时生成，外部移除在 UnitWatch 以失败完成时生成，应用主动 RemoveDisk 与会话关闭不生成）；应用没有挂起事件槽时按盘缓存一条；fan-in 的武装、跳过、静默撤销规则见实现细节。
10. 控制面扇出与会话关闭：AttachControl、DetachControl、心跳按会话内子适配器逐个发送；会话关闭按固定顺序冷拔全部盘、撤内部事件提交、以 `STATUS_CANCELLED` 完成应用挂起的批与事件槽。
11. 外部移除与心跳：设备管理器禁用或移除子适配器、驱动被系统卸载时，观测点是挂起的 UnitWatch 以失败完成（适配器被真正停掉时 miniport 在 AdapterStop/UnitTearDown 里完成它），KMDF 据此生成 TargetRemoved 并释放盘行；不持有 file object，否则会 veto 外部移除。若 PnP 把移除推迟到重启，适配器仍在跑，不发 TargetRemoved，应用侧按心跳失败看到 broken。心跳按子适配器发送，单个失败只把该盘标记 broken。
12. 安装与卸载：devtidy 只建一个根设备（KMDF），SCSI 与磁盘策略 INF 只入库；卸载时先清子设备再清根设备，并清理旧的 Root\YumeDiskSCSI 实例。
13. 回归与性能验收：按测试工作执行，验收数字见测试工作。

## 实现细节

### 对象与所有权

| 对象 | 归属 | 说明 |
| --- | --- | --- |
| 总线（KMDF 根设备） | KMDF | 持有子设备列表、会话、盘 id；不参与数据面 |
| 子适配器（SCSI 子设备） | PnP，KMDF 报告 | 一块盘一个，硬件 ID `YumeDisk\SCSIAdapter` |
| StorPort 端口与 miniport 实例 | 绑在子适配器上 | 每盘独立端口、独立 DPC、独立队列 |
| 单元 0,0,0 | miniport | 驱动入口即存在；媒体由 ConfigureUnit 交付 |
| 磁盘对象 | PnP / classpnp | 单元有媒体后由系统枚举 |
| 会话 | KMDF | 一次 open；持有盘 id 分配器与盘表 |
| 盘 id | KMDF 会话表 | 唯一来源；应用看到的 TargetId 就是它 |
| 单元状态（媒体、已停） | miniport | 唯一来源 |
| 盘到子适配器的映射 | KMDF 会话表 | 唯一来源 |

### 子设备

- KMDF 根设备改为总线驱动，使用动态子设备列表：`WdfChildListCreate` + `EvtChildListCreateDevice` + `WdfChildListAddOrUpdateChildDescriptionAsPresent`；删除用 `WdfChildListUpdateChildDescriptionAsMissing`，移除由 PnP 完成。子设备描述里带盘 id，KMDF 的每盘上下文从描述恢复。
- `YumeDiskSCSI.inf` 的 `[Manufacturer]` 增加一行 `%YumeDiskSCSI.AdapterDesc% = YumeDiskSCSI_Device, YumeDisk\SCSIAdapter`，复用现有安装段与 `YumeDiskSCSI.sys`；`[Strings]` 增加 `YumeDiskSCSI.AdapterDesc = "YumeDisk SCSI Adapter"`。硬件 ID 只是匹配键，设备类由 INF 的 `[Version] Class` 决定，仍是 SCSIAdapter；父设备保持 System 类。
- 启动完成判定：成功信号是子适配器自己的上报（`IOCTL_YUMEDISK_ADAPTER_STATE`，内核打开总线接口设备发一次；控制设备因此不设 `DO_EXCLUSIVE`，改在文件创建回调里显式预约唯一应用会话）。上报走到总线后，KMDF 用 `PhysicalPdo` 匹配 Starting 盘行、校验 `AdapterFdo` 的 base PDO 是同一个 PDO、校验组件版本，然后 settle。没有上报就一直等：PDO 创建后到子适配器起来之前的窗口不做承诺，驱动镜像/加载/签名/重启等外部因素不观察、不兜底（见 `docs/projects/driver/lifecycle-guarantees.md` §1.1）。
- 子 PDO 的 cleanup 回调是两种事件的观测点：我们自己标记缺失后的移除完成，以及外部禁用/移除。用 Phase 区分，不另设标志。

### 盘 id 与子设备身份

- 子设备描述携带盘 id；表项 `盘 id → 子设备` 只在会话表一处。
- 任何 cleanup、事件投递、内部提交完成，都先校验"表项仍指向本子设备"，不匹配就丢弃，不投递、不释放。防止盘 id 回收后迟到的事件串到新盘上。
- 释放时机：应用 RemoveDisk 的盘 id 在应答前释放；非应用发起的移除（安全弹出、外部移除）在 TargetRemoved 已生成（投递或缓存）之后释放。
- 事件出口按 TargetId 查表，查不到就丢弃；事件记录里的 TargetId 改写也只对查得到的表项做。

### Phase 与拒绝矩阵

| 当前 Phase | 请求 | 结果 |
| --- | --- | --- |
| 空闲 / Starting | CreateDisk（新 id） | 允许，进入 Starting |
| 任意 | CreateDisk（同一 id） | `OBJECT_NAME_COLLISION`，零副作用 |
| Starting | RemoveDisk | `DEVICE_BUSY` |
| Ready | RemoveDisk | 冷拔，进入 Stopping |
| Ready | 系统 STOP UNIT（LoEj=1） | 安全弹出，进入 Stopping |
| Stopping（安全弹出） | RemoveDisk | 放弃排水，以取消完成系统 SRB，转为冷拔 |
| Stopping（安全弹出） | 重复 STOP UNIT | `DEVICE_BUSY` |
| Stopping（冷拔） | RemoveDisk / STOP UNIT | `DEVICE_BUSY` |
| EjectPending | RemoveDisk | 冷拔 |
| EjectPending | STOP UNIT | 重新排水，新预算，attempt+1 |
| Removing | 任何请求 | `DEVICE_BUSY` |
| 任意 | 会话关闭 | 停止新命令，逐盘冷拔；Starting 的盘回滚启动 |

### 建盘事务

- 顺序：校验盘 id、盘数上限、页路径的 section（槽路径不校验）→ 分配盘 id → 添加子设备 → 等子适配器上报启动结果 → AttachControl（登记 submit routine/context 与完成回调）→ ConfigureUnit（携带会话 id、几何、只读、模式与 section 对象，槽路径的 section 为 0）→ 挂 UnitWatch → 回应用成功。
- `ConfigureUnit` 返回成功表示媒体就绪、总线变化已发出；磁盘对象由系统异步枚举，应用收到成功不等于盘符已出现，本轮不去等盘符。
- section 引用：KMDF 在 ConfigureUnit 期间持有 section 对象引用，调用返回后释放；miniport 映射视图失败时不保留映射。
- 失败回滚顺序：撤 UnitWatch → Detach → 子设备标记缺失 → 释放盘 id → 回错误。应用只看到成功或错误。

### 路径模式与页校验

- 建盘只有一种拒绝：应用声明页路径、但 section 不合法。槽路径传不传 section、传什么，都不拒绝。
- 建盘载荷增加 `Flags`，位 0 = Page；AppKernel 由 `PageDelivery` 映射，线上不再用 `MediaSection` 是否为 0 推断模式。公开 API 不变。
- 页路径校验在 KMDF 入口一次完成，失败零副作用：解析句柄（Section 类型、带 READ|WRITE）；查询 section 大小，要求不小于 `DiskSizeBytes`；`DiskSizeBytes` 必须等于 `SectorCount × SectorSize`。只校验页路径需要的材料。
- 槽路径不解析 `MediaSection`（不调 `ObReferenceObjectByHandle`）、不校验、不拒绝；转发 ConfigureUnit 时把 `MediaSection` 写 0。传了 section 的槽盘照常创建，只等投槽批。
- 页路径带的多余内容不校验；槽路径不看 section 的类型和长度。多给的不管。
- ConfigureUnit 的载荷带模式；miniport 把模式与视图一起写进单元，单元进入 Ready 后模式只读。
- 页路径下 ReadBatch/WriteBatch 仍然照常受理，按现有 idle 语义返回：批不填槽、不报错、不拒绝。页 I/O 的搬运不经过槽，但投来的槽批不是建盘失败，也不是路径错误，这个行为保持不变。
- StartIo 分支：Page 只走视图，Slot 只走批队列。页盘不再逐 I/O 做"尝试页、失败退槽"；视图缺失或单元不在 Running 时以未就绪或取消失败，不回退到槽。
- 拆除顺序：先关受理（单元状态离开 Running），再取消在飞读写，最后清模式与视图。StartIo 只在关卡前进入，读模式不需要锁。
- 页路径在 ConfigureUnit 里映射并预锁定整个视图（按磁盘大小建 MDL、`MmProbeAndLockPages`），StartIo 锁内快照、锁外拷贝、当场完成，没有媒体 worker；槽盘不映射视图。

### 两条清理路径

| | 安全弹出 | 冷拔 |
| --- | --- | --- |
| 触发 | 资源管理器弹出、托盘安全删除硬件（系统 START STOP UNIT） | RemoveDisk、会话关闭、surprise removal、驱动卸载、外部移除 |
| StopPending | 发，带 attempt | 不发 |
| 排空与预算 | 双向关门、排空读写与媒体、等 AdoptStagingAck，5+3 秒 | 无预算，取消全部在飞读写与槽 |
| 系统 SRB | 排空并收到 ack 后用成功完成 | 不涉及（转入冷拔时以取消完成） |
| 单元停止后 | 停单元、通知总线变化、报 stopped；KMDF 生成 TargetRemoved、删子设备 | 停单元、通知总线变化、报 stopped；KMDF 删子设备，RemoveDisk 应答在移除完成后返回 |
| 应用看到什么 | StopPending；成功后 TargetRemoved；失败后 SRB 失败、无 TargetRemoved | RemoveDisk 应答；挂起的批以 `STATUS_CANCELLED` 完成；无 TargetRemoved |
| 失败停在哪 | 预算耗尽：系统 SRB 失败，单元停在 EjectPending，子设备保留，可重试 | miniport 能强制完成，不存在半停 |
| 后续动作 | 再次 STOP UNIT 重新排水；RemoveDisk 转冷拔；会话关闭转冷拔 | 无 |

- 安全弹出期间的新写继续以 ABORTED COMMAND 拒绝；新读继续服务到单元停止。
- 冷拔不保证缓存落盘：文件系统与页缓存里的脏数据随磁盘对象移除丢弃。只有安全弹出保证排空。这是产品语义，不是缺陷。

### UnitWatch

- KMDF 挂起、miniport 完成；带 token，撤销后的迟到完成按 token 丢弃。
- 完成条件：安全弹出 = 系统 STOP UNIT 已成功完成 + 媒体终止 + 读写与槽清空；冷拔 = 媒体终止 + 读写与槽清空（不涉及系统 SRB）。
- 外部移除时 miniport 的 surprise 取消同样完成 UnitWatch（失败状态）；KMDF 已进入 Removing 时只做幂等检查。

### 事件通道

- StopPending：只来自安全弹出，miniport 产生，带 attempt；KMDF 把记录里的 TargetId 改写为会话盘 id 后交给应用。
- TargetRemoved：由 KMDF 生成，三种时点：
  1. 安全弹出在 UnitWatch 完成时生成，不等子设备移除，避免被卷栈拖住；
  2. 外部移除在 UnitWatch 以失败完成、且盘为 Ready 且没有本驱动的移除事务时生成；
  3. 应用主动 RemoveDisk、会话关闭、进程退出不生成。
- 缓存：应用没有挂起事件槽时，每盘最多缓存一条 TargetRemoved。应用下次提交事件槽时先返回缓存记录，再武装子适配器。
- fan-in 武装规则：只武装 Ready 的子适配器；已武装的跳过；子设备移除时静默撤内部提交，KMDF 丢弃其完成，不完成应用请求；两个子适配器几乎同时完成时，先到者完成应用请求，后者按盘缓存一条记录。
- 会话关闭时先撤所有内部提交，再以 `STATUS_CANCELLED` 完成应用挂起的事件槽。

### 会话关闭

本轮 exclusive 单会话。顺序固定：

1. 停新命令（后续请求按关闭中的状态拒绝）；
2. 逐盘冷拔：Starting 的盘回滚启动；Stopping（安全弹出）的盘转冷拔；EjectPending 的盘冷拔；
3. 等全部子设备移除完成；
4. 撤所有内部事件提交；
5. 以 `STATUS_CANCELLED` 完成应用挂起的读写批与事件槽；
6. 关闭 transport，释放会话。

### 心跳与外部移除

- 心跳按子适配器发送；单个子适配器失败只把该盘标记 broken，不影响其它盘；全部失败或传输层错误才终止会话。
- 外部移除（设备管理器禁用/移除、驱动被系统卸载）：挂起的 UnitWatch 以失败完成是观测点。Phase 为 Ready 且 StopKind 为 None 时判为外部移除：置 Removing/ControlStopExternal、标记 broken、入队 finalize；finalize 只丢设备对象引用、生成 TargetRemoved、标记子设备缺失、释放盘行。
- WDF 子设备的对象 cleanup 不参与外部移除：用户态 `pnputil /remove-device` 之后 devnode 消失但驱动栈可能被推迟到重启，cleanup 不会运行；同一观测点也是 surprise/驱动卸载的收尾。
- 子设备移除被卷栈或打开的文件拖住：推进方是 PnP 与卷栈，KMDF 不设超时、不重试、不换路径；盘停在 Removing，会话关闭继续等。

### 数据面

- 只改两处：转发入口把 `Header.TargetId` 改写为 0；ReadBatch/WriteBatch 按盘投到对应子适配器的 submit routine。批格式、槽、AIMD、页交付不动。
- 完成回调沿用现有 token 机制，slot 里带会话 runtime，不按子适配器分表。

### 资源、原子性与等待

- 承诺资源：一个子设备（devnode、StorPort 端口、miniport 实例）、一个盘 id、一个 section（page）。受理时逐项检查；启动与 ConfigureUnit 是唯一可能失败的步骤，失败即删子设备。
- 背压：没有全局队列；子设备的启动与移除由 PnP 按设备串行。
- 可强制回收：在飞 SRB、批、槽、媒体 worker 都归 miniport，单元停止或子设备移除时由它自己取消。
- 等待与推进方：子设备启动（PnP 与 miniport）、ConfigureUnit（miniport，同步命令）、UnitWatch（miniport）、子设备移除（PnP 与卷栈）、会话关闭（逐盘冷拔完成）。安全弹出保留现有 5+3 秒预算；其余等待不设超时。
- 银行家模型退化成"建一盘要一整套子设备资源"，没有跨盘分配图；建盘只有成功与回滚到无两种结果，拆盘只有停住并移除一种结果。
- 会话盘数用一个新常量约束（例如 16），到达上限按拒绝处理，零副作用。
- 锁纪律：会话表、事件缓存、武装状态由会话锁保护；调用 miniport 的命令与等待都在锁外，不持会话锁等 PnP 或 miniport。

### 节点与剩余边

拆成五个节点，其中三个由我们实现：

1. 应用（外部）：只发 Create、Remove、读写批、事件槽。
2. 会话（KMDF）：只做盘 id 分配、按 id 把命令交给对应盘节点、一条应用事件队列、关闭时遍历盘节点。不持有任何盘的运行状态，不在锁里调用 miniport 或等 PnP。
3. 盘节点（KMDF，每盘一个，N 个之间没有边）：子设备、endpoint、Phase、本盘的事件提交、心跳、TargetId 改写、停单元与删子设备的顺序。盘节点之间不共享锁、不互相调用。
4. 单元（miniport，每盘一个）：媒体、读写、停止；只通过 endpoint 与盘节点说话；总线变化直接发给 PnP，不经过 KMDF。
5. PnP 与 StorPort（外部）：设备生命周期与磁盘对象。

剩余边，每条只有一个方向，没有回环：

| 边 | 方向 | 内容 |
| --- | --- | --- |
| 应用 ↔ 会话 | 双向，协议 | 命令与事件槽；事件由会话队列供给 |
| 会话 → 盘节点 | 调用 | create、remove、按 id 转发命令 |
| 盘节点 → 会话 | 记录 | 结束时把 TargetRemoved 与错误记录放进会话队列 |
| 盘节点 ↔ 单元 | endpoint | 提交与完成；没有别的通道 |
| 盘节点 ↔ PnP | 调用与通知 | 子设备 present/missing、状态通知 |
| 单元 → PnP | 通知 | 总线变化；KMDF 不在这条边上 |
| 安装器 → PnP | 安装期 | 根设备与 INF |

这样拆掉的耦合：删盘顺序变成盘节点内部的步骤；心跳与 Attach/Detach 的扇出变成盘节点自己的动作；事件 fan-in 变成"每盘一个内部提交 + 一条会话队列"；TargetId 改写归盘节点；会话只剩 id 表与事件队列，不需要全局锁。

消不掉的边：应用协议、设备所有权（PnP）、两个驱动之间的 endpoint、会话与盘节点的父子关系、单元到 PnP 的总线变化。这些由所有权决定，不是设计选择。

### 各节点的独立约束

每个节点只靠自己的状态就能检查，不要求其它节点配合：

| 节点 | 独立成立的约束 |
| --- | --- |
| 会话 | 活跃盘 id 唯一；释放后复用由"表项仍指向本子设备"的身份校验兜住。路由一次查表，查不到即丢弃。每盘最多一条 TargetRemoved 缓存与一条 StopPending；应用事件槽最多一个挂起。关闭时遍历盘节点，不持表锁调用。 |
| 盘节点 | Phase 单向推进，EjectPending 是 Stopping 的子状态。每盘一个内部事件提交、一个 UnitWatch。TargetId 只在本节点改写。结束时只产生一条终止记录、只写会话队列，不调用兄弟节点。 |
| 单元 | 路径模式只读；媒体状态单一；受理与取消归单元。UnitWatch 每个 token 恰好完成一次。总线变化只在媒体转换时发一次。 |
| 数据面 | 页与槽由模式决定，运行期不互切。批受理不看模式；页盘不填槽，槽盘不碰视图。 |

### 剩余边上的保证

| 边 | 一侧保证 | 另一侧保证 | 违约结果 |
| --- | --- | --- | --- |
| 应用 → 会话 | 只发公开协议内的命令；事件槽一次挂一个；需要弹出时在预算内回 ack | 命令恰好一次应答；事件恰好一次投递或缓存；关闭时挂起的批与事件槽以 `STATUS_CANCELLED` 完成 | ack 超时：系统 SRB 失败、单元停在 EjectPending；应用消失：会话关闭冷拔全部盘 |
| 会话 → 盘节点 | 不持表锁调用；同一盘不并发进入两次 | 单一终止记录；不调用兄弟节点 | 本次请求按 Phase 拒绝，零副作用 |
| 盘节点 → 单元 | 一个 token 一次提交；撤销后不再调用 | 每个 token 恰好一次完成，取消与移除时也完成 | 提交失败：盘标记 broken；完成由 miniport 保证，不设超时兜底 |
| 盘节点 → PnP | 不超时、不重试；移除完成前不释放盘 id；安全弹出生事件在单元停止时 | 设备到达终态：started 或 problem；removed 或被卷栈阻塞 | problem：删子设备并回滚建盘；移除阻塞：盘停在 Removing，会话关闭继续等 |
| 单元 → PnP | 媒体转换时恰好一次总线变化 | 系统枚举或反枚举磁盘对象 | 枚举延迟由 PnP 承担，KMDF 不等 |
| 安装器 → PnP | 安装期建根设备与三个 INF；卸载时先删子设备 | 安装与移除按 PnP 状态机推进 | 安装失败整体失败，不进入运行期 |

### 原子性与有界完成

| 操作 | 结果只有 | 原子 | 推进方与界 |
| --- | --- | --- | --- |
| 建盘 | 成功，或什么都没做 | 是 | 子适配器上报启动结果；PDO 之后没有上报就一直等（外部因素，不兜底）；ConfigureUnit 同步返回；任一步失败按回滚顺序撤销 |
| ConfigureUnit | 媒体就绪，或失败并回滚子设备 | 是 | miniport 同步完成 |
| UnitWatch | 恰好一次完成 | 是 | miniport；安全弹出还等系统 SRB 成功，冷拔不等 |
| 冷拔 | 停住并移除 | 否，分步 | miniport 可强制；PnP 移除不可强制、无超时 |
| 安全弹出 | 单元停止并移除，或停在 EjectPending | 否 | 应用 ack 5 秒 + 接管 3 秒预算；系统 SRB |
| 事件投递 | 投递或缓存 | 是 | 会话队列，不等待 |
| 会话关闭 | 全部子设备移除后关闭 | 是 | PnP 移除完成 |
| 心跳失败 | 只把该盘标记 broken | 是 | 失败即标记，不重试、不跨盘 |

### 资源与聚合

| 操作 | 承诺资源 | 背压 | 可强制回收 |
| --- | --- | --- | --- |
| 建盘 | 子设备（devnode、StorPort 端口、miniport 实例）、盘 id、section 与视图（page）、事件缓存槽 | 会话盘数上限，超出明确拒绝 | 无，尚未开始 |
| 冷拔 | 无新增 | PnP 移除不可强制 | 在飞 SRB、批、槽、媒体 worker（miniport） |
| 安全弹出 | 无新增 | 应用 ack 5+3 秒 | 读写排空、媒体终止（miniport） |
| 数据面 | 批与槽内存（应用提供） | 批满、槽满（应用侧） | 批与槽（miniport 取消） |
| 事件 | 每盘一条 TargetRemoved 缓存 | 应用一个挂起事件槽 | 无 |
| 心跳 | 每盘一个命令周期 | 无 | 无 |

聚合点只有两处：

1. 每盘的 UnitWatch：安全弹出 = 系统 SRB 成功 + 媒体终止 + 读写与槽清空；冷拔 = 媒体终止 + 读写与槽清空。它是删子设备的唯一聚合点。
2. 会话的关闭：全部子设备移除完成 = 关闭完成。它是会话终止的唯一聚合点。

不聚合：建盘、错误、心跳、数据面批都按盘独立；一个盘的失败不跨盘传播，也不阻塞其它盘的建、拆、弹出。

### 耦合面与已知限制

耦合面（实现时要逐条检查）：

1. KMDF 与 PnP 的子设备生命周期：创建靠子设备列表，启动只靠 miniport 的反向上报（PDO 之后无上报就一直等，不观察 devnode、不兜底），移除靠 PnP 与卷栈。启动窗口是外部不可控区，KMDF 不做承诺。
2. KMDF 与 miniport 的内部协议：启动上报、ConfigureUnit、RemoveUnit、UnitWatch、Per-adapter Attach/Detach/心跳、会话 id 共用、TargetId 改写。两个驱动必须同版本发布，版本在 Attach 与启动上报两处校验。
3. 应用与 KMDF 的事件语义：TargetRemoved 的生成时机与缓存规则；应用没有挂起槽时不能丢事件。
4. 单元与磁盘对象的异步关系：ConfigureUnit 成功早于磁盘对象出现；磁盘对象可能先于单元消失（系统单独卸载磁盘对象），KMDF 不观测这种卸载，后续总线变化可重新枚举。
5. 删除顺序：停单元 → 通知总线变化 → 报 stopped → 删子设备。顺序错会让卷栈在 adapter 移除时还挂着 I/O。
6. KMDF 内部共享状态：会话表、事件缓存、武装状态共用会话锁；任何持锁调用 miniport 都会把等待带进锁里。
7. 心跳扇出：一个子适配器失败不能终止会话，否则单盘故障会放大成会话故障。
8. 安装与卸载：父设备与子设备的树形关系；devtidy 只需建根设备，purge 要覆盖子设备。

已知限制（完成后仍存在，不是本轮能消除的）：

1. 每盘 4K 速率仍受单端口约 58–60k 的限制；多盘时每盘上限是 min(58–60k, CPU 余量/盘数)，不是"永远保持单盘速率"。
2. CPU：每 58k 的 4K 页读约消耗 2 个核；8 vCPU 的机器大致支持 3–4 块盘各自满速，更多盘时每盘下降，这是 CPU 限制而不是共享完成路径。
3. 子设备移除可能被卷栈或打开的文件拖住，没有超时；会话关闭会等它，与今天卸载等模块收位同类。
4. 系统单独卸载磁盘对象（不卸载 adapter）不通知 KMDF：单元保持"媒体在、盘对象不在"，应用看到的是盘对象消失；要重新得到盘对象需要一次总线变化。本轮接受这个限制。
5. 冷拔丢弃未落盘的脏数据，只有安全弹出保证排空。
6. 事件缓存按盘上限一条；应用长期不提交事件槽时缓存条数等于有盘的子适配器数。
7. fan-in 在"事件完成到应用重新提交"之间的窗口需要缓存，实现时容易出现丢事件或重复投递。
8. TargetId 改写让 miniport 看不到会话级编号，抓包与日志要按子适配器+本地 0 关联。
9. 子设备启动失败没有内核 PnP 通知；已确认 KMDF 不查询 devnode、不检测签名/加载/重启，PDO 之后只等子适配器上报，没有上报就一直等；这类驱动问题属于外部不可控因素，由用户解决。
10. 每个子适配器都带一个 StorPort 实例、一个 miniport 实例与一个 flush 线程（页路径没有媒体 worker；控制器线程删除），盘数增加时内存与线程数线性增长。
11. 路径模式在建盘时固定，运行期不能切换；要换模式必须拆盘重建。页路径要求 section 大小不小于磁盘大小，由 KMDF 在创建入口校验，miniport 映射时仍校验自己的输入；槽路径忽略 section，传了也不校验。

## 测试工作

- 形态验证：单/双/三盘 4K Q32 页读与槽读、1M Q8 读，记录每盘与合计。页读目标每盘约 58k，槽读目标每盘 58–63k。
- 建拆盘循环 50 次：无残留子设备、无残留盘符、无句柄泄漏；无盘时设备管理器不出现子适配器。
- 路径模式：页盘的 section 长度小于磁盘大小或句柄类型错误，建盘入口拒绝且不创建子设备；槽盘带 section 照常创建，section 不被解析、不映射，槽批正常；页盘的 4K 读写全部由视图服务，槽批计数为 0；页盘建好后投一副读批与写批，批按 idle 返回、不报错、页读写吞吐不变；槽盘没有视图；页盘拆除时在飞读写以取消或未就绪完成，不落回槽路径。
- 冷拔：盘上有打开的文件时 RemoveDisk，确认取消全部读写与槽、磁盘对象随总线变化消失、子设备移除完成后应答返回；不要求重启。
- 安全弹出：资源管理器弹出与托盘安全删除各跑一次，确认 StopPending、AdoptStagingAck、系统 SRB 成功完成、TargetRemoved 到达、子设备移除；预算耗尽场景确认停在 EjectPending，并分别验证再次 STOP UNIT、RemoveDisk、会话关闭三条后续动作。
- 失败注入：版本不匹配、ConfigureUnit 失败、子设备启动失败（含 PnP 报问题码）。确认删除子设备、释放盘 id、会话仍可用。
- 外部移除：设备管理器禁用/移除一块盘对应的子适配器，确认 TargetRemoved 到达、盘 id 释放、其它盘不受影响。
- 事件缓存：应用不提交事件槽时执行安全弹出，确认 TargetRemoved 在下次提交时返回且只返回一次。
- 事件并发：两块盘同时安全弹出，StopPending 与 TargetRemoved 不丢、不串盘。
- 系统单独卸载磁盘对象后再次枚举，确认单元仍可用；随后 RemoveDisk 正常。
- 心跳与独立性：禁用一块盘的子适配器后，其它盘的心跳、读写、建盘与拆盘继续；一块盘的 PnP 移除被打开的文件拖住时，其它盘操作不被阻塞。
- 回归：7 个 suite、eject suite、驱动卸载与重装。
- 验收：双盘 4K 页读合计 ≥ 110k（每盘 ≥ 55k），双盘 4K 槽读合计 ≥ 110k；三盘页读每盘 ≥ 55k（受 CPU 允许时）。

## 开发原则

1. 极简核心：本轮只做"按盘一个子适配器 + 单单元 SCSI + 路由"。不做 adapter 复用、会话共享、节点持久化，不新增应用协议字段；子设备只实现动态子设备一种，不保留静态池分支。
2. 激进更新：把 KMDF 的"单 adapter 绑定"直接替换为按盘子设备与路由，不保留"回落到第一个 adapter"的分支；SCSI 删除多 target 与建单元任务，不保留多单元兼容路径。
3. 单一来源：盘 id 与盘到子适配器的映射只有 KMDF 会话表一处；子设备生命周期由 PnP 与 KMDF 列表唯一持有；单元状态只有 miniport 一处；事件完成只有一个决策点。
4. 边界检查：TargetId 的会话/本地改写只在盘节点的入口与事件出口两处；盘 id 范围、会话盘数上限、页路径的 section 类型与长度在创建入口一次校验，槽路径不校验 section；Phase 拒绝矩阵是唯一的状态检查入口；StartIo 只读模式，不重复判断页路径是否可用。
5. 结构重构：KMDF 新增 `transport/adapter/`（会话表与路由）与 `transport/child/`（子设备创建与删除），不把表与路由放进 `control/ioctl.c`；SCSI 按单单元拆掉多 target 与控制器作业队列。
6. 删除优先：实现后删除 KMDF 的单个 `MiniportDeviceObject` 绑定与"取第一个匹配接口"的循环；删除 SCSI 的 TargetId 解析、多 target 表、REPORT LUNS 多单元与建单元任务。
7. 测试覆盖：两条清理路径、Phase 拒绝矩阵、事件缓存、外部移除、建拆盘循环、失败注入、双盘事件并发都包含在本轮测试项；删除针对多 target 共享路径的旧测试。
8. 文档跟随实现：实现完成后改 `docs/projects/driver/model.md`、KMDF 与 SCSI 子项目文档、协议文档；本计划完成后删除，完成事实写入 `docs/progress/2026-12-11.md`。
9. 语言风格：文档与注释沿用总线、子适配器、单元、盘 id、事件槽、冷拔、安全弹出等术语；每条改动写清执行者、动作对象和结果，例如"RemoveUnit 关门后取消全部读写与槽，再报 stopped"，不用比喻词和抽象口号。
