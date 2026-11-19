# STOP 握手与 staging 接管（收窄版）

状态：驱动与应用侧已实现，构建与单测通过；VM 干净弹出通过，排水超时与 ack 丢失用例待补。
执行同时遵循：

- [`docs/development/development-principles.md`](../development/development-principles.md)
- [`docs/development/workflow.md`](../development/workflow.md)
- [`docs/development/runtime-structure.md`](../development/runtime-structure.md)
- [`docs/progress/README.md`](../progress/README.md)

## 1. 目标

1. **STOP 进入弹出**：`START STOP UNIT(LoEj=1)` 到达后置 `EjectPending`，之后新写 SRB 一律
   以 `SRB_STATUS_ERROR` + sense `ABORTED COMMAND` 拒绝（不用 `BUSY`，避免重试落在设备摘除后）。
2. **先排水位**：驱动压住 STOP 不通知应用，等该 target 在途写排空，**上限 5 s**；超时直接
   按弹出失败完成，不进入接管阶段。
3. **排水位后通知应用**：交付 `StopPending` 事件（原 `AdoptRequest`，编号不变）。
4. **应用接管 staging**：把“已 ack、未提交”的记录移入 media 独立缓冲，**3 s 内**回
   `AdoptStagingAck`；成功完成 SRB，失败/超时 SRB 报错、设备保留。
5. **失败复位**：拒绝 STOP 后清 `EjectPending` 与 latch，恢复接受写；下一次弹出可重走。
6. **ack 丢失 = 该盘不可继续用**：应用侧 ack 发送失败或超时，不能静默继续——先释放
   target，再把该盘标记为“同步中/不可用”，由用户显式处理（避免独立缓冲与后续写对
   同一 offset 乱序）。
7. **标准对齐（可选但推荐）**：读 CDB 的 `NO_FLUSH(bit2)` 与 `IMMED(bit0)`；
   `NO_FLUSH=1` 跳过排水位，`IMMED=1` 立刻完成。
8. **保留**：media 停泊、`Syncing`、停止按钮、退出确认、同步中删除拒绝；PnP/unit 移除
   路径维持 best-effort 接管。

## 2. 现状

- 驱动已有 `EjectPending`、event-id 水位、`DiskQueueEjectSrb`、`AdoptStagingAck` 与 3 s
  ack 等待；排水位超时仍是 30 s，写入口拒绝的状态码待定。
- 应用已有 `adopt_managed_disk_staging`（3 s）与 `AdoptQueue`（host-media），
  `Syncing = cache_busy() || adopted_count() > 0`。
- 事实：系统弹出路径上接管几乎总是 0（排水位被 staging 名额卡住），接管是安全网；
  PnP 意外移除才是它能真正捞到数据的路径。

## 3. 工作内容（按顺序）

1. **驱动写入口**：`EjectPending` 时返回 `SRB_STATUS_ERROR`，sense 填 `ABORTED COMMAND`；
   确认不会让文件系统把卷标脏。
2. **排水位超时**：30 s → **5 s**；超时完成 SRB error，复位 `EjectPending`，不动事件 latch
   （还没通知应用）。
3. **STOP 成功后交付 `StopPending`**：排水位完成才投递；等 ack 3 s；ack 失败/超时完成
   SRB error 并复位 `EjectPending`/latch。
4. **协议改名**：`YumeDiskDiskEventAdoptRequest` → `YumeDiskDiskEventStopPending`（保持 = 2），
   同步 AppKernel/BackendRust/客户端/rust-cli 的事件名与注释。
5. **应用 ack 失败处理**：`report_managed_disk_staging_adopted` 失败 → 释放 target，
   网络盘进入 `Syncing`，其它盘进入 `Invalid`；不要静默回到正常态。rust-cli 同样
   释放 target 并打印错误。
6. **CDB 位解析**：`NO_FLUSH=1` 跳过排水位直接完成；`IMMED=1` 校验后立刻完成。
7. **文档**：`io-lifecycle.md` 更新时序、状态码、失败语义与最坏耗时；progress 记录实现与验证。

## 4. 实现细节

- **排水位判据**：`PendingWriteCount` 里 `EventId <= WatermarkEventId` 的写全部被应用 ack。
  只等应用接手，不等 cache、不等远端。
- **预算**：排水位 5 s + 接管 3 s，最坏 8 s；classpnp 会对失败的 STOP 重试，用户感知最坏
  可能是 3 倍，文档写明。
- **失败语义**：排水位超时 → 弹出失败、设备保留、应用状态不变；接管失败 → 同上。
- **接管成功但 ack 丢失**：应用已经把记录移出 staging，驱动 3 s 等不到 ack，按失败
  完成弹出 SRB 并保留设备；应用必须释放 target 并停用该盘，否则独立缓冲与后续写会
  对同一 offset 乱序。
- **事件顺序**：`StopPending` 先于 `TargetRemoved`（PnP 路径）；latch 仍然按 kind 分别记录，
  不会互相覆盖。
- **不改的部分**：`Syncing` 的判据（`cache_busy() || adopted_count() > 0`）、卡片“缓存中”
  只看 cache、冷拔保持 alpha6.1。

## 5. 测试

- 单元：
  - `EjectPending` 时写入口返回 `ABORTED COMMAND`；
  - 排水位超时（5 s）完成 SRB error 并复位；
  - ack 超时/失败完成 SRB error 且 latch 可重投；
  - 应用 ack 失败 → 释放 target 并置为不可用；
  - `NO_FLUSH=1` 跳过排水位、`IMMED=1` 立刻完成（CDB 位表驱动）。
- VM：
  - 干净弹出：排水位立即完成 → `StopPending` → 接管（预期 0 条）→ 设备移除；
  - 用 yddr `hold` 堵住媒体写 → 排水位 5 s 超时 → 弹出失败、设备保留、可继续读写；
  - 接管失败注入（临时让 `adopt_pending` 返回错误）→ 弹出失败、staging 不丢；
  - ack 丢失注入 → 驱动 3 s 超时、弹出失败；应用释放 target 并置为不可用。
- 构建回归：SCSI/KMDF 0 警告、`cargo test`（host-media / rust-cli / tauri-client）、`pnpm build`。

## 6. 开发原则

按 [`development-principles.md`](../development/development-principles.md) 的九条，逐条写成本次改动的约束。

### 1. 极简核心原则

- 只改四类行为：写入口的拒绝状态码、排水位预算 30 s → 5 s、事件名
  `AdoptRequest` → `StopPending`、ack 丢失后的应用侧处置。其余代码不动。
- 不新增协议字段：`AdoptStagingAck` 的命令号与载荷保持原样；`NO_FLUSH` / `IMMED`
  只读 CDB 已有位，不扩 CDB，也不加 IOCTL。
- 不新增线程和定时器：排水位与 ack 等待继续用现有 flush worker，不加新的状态机。
- UI 不加过程文案：弹出失败用现有错误展示，不写“正在等待应用接管”之类的说明。

### 2. 激进更新原则

- `YumeDiskDiskEventAdoptRequest` 一次改名到 `YumeDiskDiskEventStopPending`，驱动、
  proto、AppKernel、BackendRust、客户端、probe 同步改，不留别名与兼容分支。
- 删除“STOP 立刻完成”的旧路径，不保留开关：排水位是唯一路径。
- 不保留“排水位超时仍尝试接管”的分支：超时直接失败。

### 3. 单一来源原则

- 写拒绝的唯一依据是 `disk->EjectPending`：批量写入口 `DiskQueueWriteSrb` 与
  media 直写入口读同一个字段，不新增“弹出中”的第二份标志。
- 排水位与 ack 的生命周期只由 flush worker 持有的 `YUME_FLUSH_REQUEST` 推进；
  事件 latch 只记录“要通知应用”，不记录进度。
- 接管成功后记录只由 media 的 adopted 缓冲持有，staging 里不留副本；失败后
  media 里不留半份。
- “盘不可用”只有一个持有者：客户端的磁盘状态；驱动不记录，UI 不复制。

### 4. 边界检查原则

- 预算常量只在 `DiskQueueAdoptEjectSrb` 取（5 s + 3 s），其他位置不重复计时。
- `EjectPending` 的拒绝判断抽成一个共享判定，批量写入口与 media 直写入口共用，
  避免两处各写一套条件。
- `AdoptStagingAck` 的 target、命令号、等待状态只在 `DiskHandleAdoptStagingAck`
  校验一次；重复 ack、错误 target、不在等待时的 ack 一律不改变状态。
- CDB 的 `NO_FLUSH` / `IMMED` 只在 `SCSIOP_START_STOP_UNIT` 分支解析一次。

### 5. 结构重构与层次依赖原则

- 不新建模块和目录：排水位、ack 等待留在 `queue/lifecycle`，事件投递留在
  `queue/event`，C 文件继续按最小组件目录组织。
- flush worker 里“排水位 → 交付事件 → 等 ack”的分段允许拆成静态函数
  （如 `DiskDrainWrites` / `DiskWaitStopAck`），不引入中转层。
- Rust 侧不新增 trait 或封装层，`adopt_managed_disk_staging` 保持现有签名与位置。
- 改名覆盖 proto / AppKernel / BackendRust / 客户端 / probe，不允许某一层留着旧名
  再在别处翻译。

### 6. 删除优先原则

- 删除 `YUME_ADOPT_DRAIN_TIMEOUT_MS = 30000`，只保留 5 s 的弹出预算与 3 s 的 ack 预算。
- 删除旧事件名与描述旧语义的注释，不写“原名 AdoptRequest”的过渡说明。
- 删除断言旧语义的测试（30 s 预算、立刻完成 STOP），改写为 5 s 与新时序。
- 本 TODO 完成后删除对应条目，`todo-stop-adopt.md` 只保留未完成项。

### 7. 测试覆盖原则

- 驱动单元覆盖四个窗口：`EjectPending` 时批量写与直写都返回
  `SRB_STATUS_ERROR` + `ABORTED COMMAND`；排水位 5 s 超时完成 SRB error 并复位；
  ack 超时/失败完成 SRB error 且 latch 可重投；`NO_FLUSH` / `IMMED` 位表。
- 客户端单元覆盖 ack 发送失败后磁盘进入不可用，后续不会回到可写。
- VM 覆盖三条路径：干净弹出（接管 0 条）、yddr `hold` 堵住媒体写导致 5 s 超时、
  ack 丢失导致驱动超时失败且应用停用该盘。
- 改完清掉与旧命名、旧预算相关的失效用例，不留下验证历史行为的测试。

### 8. 文档跟随实现原则

- [`docs/protocols/driver-app/io-lifecycle.md`](../protocols/driver-app/io-lifecycle.md)
  的“系统弹出与 staging 接管”按新时序改写：拒绝状态码、5 s + 3 s、失败与不可用语义，
  删除旧描述。
- [`docs/validation/Windows驱动问题排查笔记.md`](../validation/Windows驱动问题排查笔记.md)
  §3.12 同步事件名与时序，不保留 `AdoptRequest`。
- 完成项写进 `docs/progress/` 当天文件，只记当前行为与验证结果。
- 本文件只描述未完成项，不写“已改为……”的历史。

### 9. 语言风格原则

- 事件名统一 `StopPending`：代码、proto、日志、文档用同一个词，不再出现
  `AdoptRequest`；保留现有术语 `staging`、`target`、`SRB`、`slot`。
- 注释写执行者、动作、结果，例如“flush worker 在 5 s 内等到水位内的写被应用 ack，
  再交付 `StopPending`”；不写“完成排空阶段”这类抽象名称。
- 失败语义直接写“弹出失败，设备保留，应用状态不变”；不用“收口”“护栏”“落地”
  一类比喻词代替具体条件。
- 不新增垫话和段尾复述，一段只讲一件事。
