# 关闭路径 fail-fast 与 abandon 移除 TODO

状态：待执行。abandon 直接删除，不做“先保留再观察”。自触发 bugcheck 只在 debug /
checked 构建开启，release 不编译这部分功能，也不保留任何超时兜底：release 遇到清理
真的卡死时表现为硬挂——控制设备打不开、App 退不掉、系统重启卡住，只能断电。这是有意
保留的 bug 暴露方式，不再用有界泄漏把问题掩盖掉。

设计输入：[2026-12-03-abnormal-close-redesign.md](./2026-12-03-abnormal-close-redesign.md)
（问题、A-E 方案和历史分析）。其中“方案 A 待观察、方案 C 待决策”的结论由本 TODO 取代；
本轮不采用方案 C，不改 App 侧协议。

## 目标要求

- abandon 直接删除：删除保留请求、保留 runtime、放弃 miniport handle 的整条路径，
  生产代码不再存在“请求永久 pending + 缓冲不释放”的静默状态。
- debug / checked 构建：清理返回后验证 owner 已结清；不结清、阶段超时或 sweep 残留时
  写快照并 bugcheck。bugcheck 和快照只在 debug 构建启用，用于开发和压测直接抓 bug。
- release 构建：不编译自触发 bugcheck、快照和测试钩子；关闭路径只做“等到 owner 结清”
  一件事。清理真的卡死时，release 的等待没有超时、没有泄漏兜底，表现为硬挂
  （打不开、退不掉、重启卡住、需要断电），按驱动 bug 处理。
- 正常关闭路径行为不变：清理成功且 owner 已结清时，关闭照常完成，不增加用户可见延迟。
- 先补 `RemoveAllDisks` 与 `CreateDisk` 的生命周期竞态；否则 debug 断言会先抓到已知缺口，
  无法区分新 bug。
- 开发阶段可以稳定注入故障并命中检查：清理延迟、slot 完成丢失、并发 CreateDisk /
  RemoveAllDisks、eject/reset 与关闭交叉、客户端进程中途退出。注入必须可重复、可定位，
  正常压测不得误报。
- 把关闭路径的**承诺、安全不变式、踩坑约束**和“为什么不是缺陷”的论证写成正式文档，
  并在审计复核索引登记：后续审计以这些不变式为基线，只有指出具体不变式被破坏并给出
  触发条件或代码路径时才按缺陷记录；“没有超时”“release 可能挂起”“App 无法恢复”
  这些行为本身是已论证的取舍，不再重复上报。
- release 硬挂是已知且接受的失败表现，不在本轮加“可用性优先”开关，也不保留第二条
  生产路径。
- 数据面功能和性能不退化：挂载/识别、512 MiB 顺序读写、4K 随机 I/O 与当前实现相比
  在 ±5% 以内；关闭路径只增加 debug 检查，不进入读写热路径。

## 当前现状

- 关闭预算固定 5 秒（`windows/YumeDiskKMDF/YumeDiskKMDF/session/session.c:12` 的
  `CTRL_SESSION_CLOSE_BUDGET_MS`）。关闭流程依次做：发清理命令、等在途请求归零、
  等 slot 归零、停 runtime 并关 miniport handle；任一阶段超出剩余预算就调用
  `ControlTransportRuntimeAbandon`，由 `ControlAbandonAsyncSlotRequest`
  （`transport/slot/slot.c` 约 242 行）保留已交给 miniport 的请求，不完成
  WDFREQUEST、不释放 runtime、不关 miniport handle。
- 第四轮（`ae0281c6`）已经修掉 `DiskFreeQueuedState` 不完成 posted 批 owner 的缺陷，
  以及两个写路径窗口（`InFlight` 批提前完成、排水片段与 cleanup 完成 SRB 竞态）；
  当前清理 sweep 在正常情况能完成 pending SRB、事件槽和 posted 批。
- 仍有一个已知缺口：`DiskHandleRemoveAllDisks` 没有像 `RemoveDisk` / `CreateDisk` 那样
  使用 `LifecycleBusy`。`DiskDeactivateTarget` 之后、`DiskCompleteAllPending` /
  `DiskFreeQueuedState` 之前如果有并发 `CreateDisk` 复用同一 target，instance 0 的
  sweep 会作用到新实例，新请求可能被队列 reset 丢掉。
- SCSI 的清理是同步 sweep，不等待外部 I/O；只要它进得来，就应该在有限时间内把队列和
  owner 处理完。因此“清理调用卡死”按定义就是驱动自身的 bug，不是需要兜底的外部异常。
- 关闭路径当前只有超时分支的 `DbgPrintEx`，没有阶段计数、快照和可读取的状态；
  正常关闭和 near-miss 都不留数据。
- 审计工作流把“代码行为是有意选择、但没有文档写明前提”归为第 4 类
  “取舍成立但契约缺失”，处置是补契约而不是改代码；`docs/validation/审计复核索引.md`
  的“落点”一节已经把 abandon 取舍指向 `concurrency.md`，但契约正文还没有写。本轮要把
  这段话补齐，并登记“不再按缺陷上报”的检查方法。
- 内核组件目前没有自动化测试，按 `docs/projects/driver/testing.md` 的既有约束走
  VM 手工用例；本轮也不新建内核单测框架，靠 Driver Verifier、故障注入和压测矩阵覆盖。
- `docs/tmp/todo-network-cache-slow-link.md` 是另一条待办，不在本轮执行范围。

## 工作内容

按执行顺序：

1. **直接删除 abandon，重构关闭路径。** 删除 `ControlAbandonAsyncSlotRequest`、
   `ControlTransportRuntimeAbandon*`、abandon 专用的 runtime 保留、`ControlAbandonMiniportHandle`
   的静默分支，以及“超时后不完成请求”的注释和文档。关闭路径统一成“等到 owner 结清”：
   debug 构建使用截止时间和阶段检查，超时或计数不归零时写快照并 bugcheck；release
   构建用无限等待（不设自触发崩溃），清理卡死时就是硬挂。两者在同一改动里完成，不能
   出现既没有 abandon 也没有检查的中间态。
2. **补 target 生命周期竞态。** 审计 `RemoveAllDisks` 与 `CreateDisk` / `RemoveDisk`
   的实例切换，把 sweep 限制在目标实例上：要么在 sweep 期间取得与 CreateDisk 相同的
   `LifecycleBusy`，要么让 sweep 按 instance 编号摘链、新实例的队列不被旧实例触碰。
   补并发 CreateDisk / RemoveAllDisks 压测用例。这是后续断言能可信的前提。
3. **完善 debug 不变量检查和故障快照。** 明确定义 SCSI sweep 结束时的队列空条件、
   KMDF 关闭结束时的计数零条件，以及 reason / stage 枚举。设计 nonpaged、固定布局的
   `YUMEDISK_CLOSE_FAULT` 快照，覆盖会话、target、阶段、剩余预算、`PendingSlotCount`、
   `InFlightRequestCount`、`ActiveCount`、`DirectWrites`、`MediaReaders`、最后 NTSTATUS
   和 tick；bugcheck 前写入，dump 可直接解析。所有检查放在 debug/checked 分支。
4. **SCSI 侧 sweep 自检。** `DiskHandleRemoveAllDisks` 在 `DiskCompleteAllPending` 和
   `DiskFreeQueuedState` 之后检查：posted 读/写批为空、`PendingReads` / `PendingWrites`
   为空、事件槽为空、没有 `InFlight != 0` 的批、`WriteSlotPayloadBytes` 归零。残留时
   填充快照并按“清理 sweep 残留”reason bugcheck（仅 debug）。
5. **KMDF 侧关闭验证。** 清理命令返回后，debug 构建用不超过 1 秒的短验证确认
   `PendingSlotCount`、`InFlightRequestCount` 和 runtime active 计数归零；不归零即填
   快照并 bugcheck。清理发送超时、in-flight 排空超时、slot 排空超时、runtime stop
   超时四个分支全部改成“填快照 + bugcheck”（仅 debug）；release 对应等待不设超时。
6. **调试期故障注入。** 增加只在 debug/checked 构建启用的测试钩子，release 构建不编译：
   清理阶段延迟、slot 完成延迟或丢弃、关闭预算缩短、在 deactivate 与 sweep 之间暂停以
   制造 CreateDisk 竞态。钩子输入在入口校验并打印生效值。
7. **写关闭契约、踩坑清单与审计基线。** 在正式文档里写清：
   - **承诺**：驱动对 App 和系统保证什么，失败时怎么表现；
   - **安全不变式**：编号、可检查、可测试的属性，以及每条成立的论证；
   - **踩坑约束**：历史上踩过的坑和以后改关闭路径必须守住的规则；
   - **不是缺陷的论证**：逐条列出审计可能提出的质疑（没有超时、release 硬挂、
     debug-only bugcheck、不完成请求等），说明设计前提、为什么安全、以及什么证据才算
     真正打破不变式；
   - **审计基线**：后续审计先读这份契约；要把关闭路径记为缺陷，必须指出具体不变式
     编号和触发条件或代码路径，否则按“取舍成立、契约已补”处理，不重复上报。
   同步更新 `docs/validation/审计复核索引.md` 的落点和检查方法，把“先读契约、再判
   不变式”写成可执行动作。
8. **压测与 Verifier 矩阵。** 在 `vm_win11` 上开 Driver Verifier（Special Pool、Pool
   Tracking、Force IRQL Checking、Deadlock Detection）和 WDF Verifier，按“测试工作”
   的表逐项注入并确认命中正确 reason；正常路径跑挂载/卸载循环，确认零误报、无池和
   句柄增长；记录 dump 中的快照字段并与注入项对照。
9. **文档、归档与提交。** 更新 `protocols/driver-app/concurrency.md`（关闭语义和契约
   链接）、`projects/driver/README.md`（长期规则）、`projects/driver/testing.md`
   （Verifier 和故障注入矩阵）；写清 debug bugcheck 和 release 硬挂两种表现；完成后
   按工作流归档到 `docs/progress/2026-12-03/` 并提交。

## 实现细节

- **构建分流**：用一个明确的编译期开关区分 debug/checked 与 release。debug 分支包含
  不变量检查、快照、bugcheck 和测试钩子；release 分支只保留等待逻辑，不编译检查和
  钩子。不要用运行时 registry 开关在 release 里保留 bugcheck。
- **无限等待**：现在 `ControlSendPreparedMiniportBuffer` 把 `TimeoutMs == 0` 当作
  立即轮询，不是无限等待；release 需要显式无限模式（例如 `CTRL_WAIT_INFINITE`
  哨兵，等待时传 `NULL` 超时），`KeWaitForSingleObject` 同理。debug 使用现有 5 秒
  预算或测试可调的更短预算，超时填快照并 bugcheck。
- **不变量位置**：SCSI 侧在 `RemoveAllDisks` 的 sweep 末尾、锁外完成 owner 之后检查；
  KMDF 侧在 `ControlSendSessionCleanupBounded` 返回成功之后检查。检查只读现有队列和
  计数，不新增镜像状态。
- **短验证**：debug 清理返回后等待计数归零，最多 1 秒；正常应为同步或毫秒级。超时说
  明 owner 没有被结清，属于 bug，不是“对方慢”。1 秒是防调度抖动的验证窗口，不是
  泄漏兜底。
- **快照布局**：`YUMEDISK_CLOSE_FAULT` 固定字段、固定版本号，放在设备上下文或
  nonpaged 池，启动时清零；bugcheck 前用 `KeMemoryBarrier` 后写入，字段包括
  Signature、Version、Reason、Stage、Source、TargetId、SessionId、四个计数、
  LastStatus、RemainingMs、Tick。dump 解析脚本按 PDB 偏移读取，文档给出字段表。
- **bugcheck code**：使用驱动自定义的关闭失败 code（实施时定值，避开已有公开 code），
  参数至少带 reason、stage 和两个关键计数；完整状态在快照里。文档给出 `!analyze -v`
  之外的手工解析步骤。
- **release 行为**：清理调用、计数排空、runtime stop、miniport detach 都不设超时，
  一直等到结清；没有 abandon、没有泄漏、没有自触发 bugcheck。清理真的卡死时，关闭线程
  永久阻塞，控制设备保持独占，App 无法退出，系统关机等待该文件对象，只能断电。这个
  表现写进文档，作为失败症状而不是支持状态。
- **测试钩子**：放在 `#if YUMEDISK_ENABLE_TEST_HOOKS` 或 checked 构建分支，配置从驱动
  服务的 `Parameters` 键读取，入口校验范围和类型；release 构建不编译读取逻辑。钩子
  只影响关闭路径和注入点，不进入数据面。
- **App 侧**：不做协议和结果区改动。App 的关闭和 join 预算保持现状；内核关闭卡死时
  App 的 `CloseHandle` 阻塞，App 自己也会退不掉，这是 release 硬挂的一部分。
- **dump 前提**：debug 机器开启 kernel memory dump；文档写清 `CrashDumpEnabled`、
  页面文件大小和 dump 收集路径。

### 契约文档的固定结构

落点：新增 `docs/protocols/driver-app/close-invariants.md`，作为关闭路径契约的单一来源；
`concurrency.md` 只保留关闭状态机摘要并链到该文档，不复制正文。文档至少包含：

1. **范围与责任边界**：KMDF 拥有 App 请求和输出缓冲；SCSI 只拥有磁盘侧队列和 target
   状态；系统存储栈只负责 SRB；哪些行为由哪一层决定。
2. **承诺**：关闭开始时拒绝新提交；target 先停用再 sweep；请求只在 miniport 不再写
   缓冲后完成；每个 owner 只完成一次；关闭等待不持有完成回调需要的锁；debug 检测违约，
   release 不掩盖失败。
3. **安全不变式**：至少覆盖
   - `I1` 输出缓冲只有在 miniport 不再写它之后才完成；
   - `I2` 清理 sweep 返回后，所有交出的 owner 已结清或被明确记录为仍由 miniport 持有，
     不存在丢失所有权的记录；
   - `I3` 每个 owner 只完成一次，完成权唯一；
   - `I4` 等待 owner 时不持有完成回调会获取的锁，不形成等待环；
   - `I5` sweep 只作用于已停用的目标 instance，新实例不被旧 sweep 触碰；
   - `I6` 关闭开始后不接收新 I/O，不把新请求挂在正在拆除的 target 上；
   - `I7` SCSI cleanup 是同步 sweep，不等待外部 I/O；它不返回就是驱动 bug；
   - `I8` release 不静默泄漏、不自触发崩溃，失败表现为硬挂；
   - `I9` debug 构建在 `I1`-`I7` 被破坏时留下快照并 bugcheck，不静默放行。
   每条写“成立依据”（代码路径或构造）和“验证方式”（debug 检查或压测项）。
4. **踩坑约束**：至少记录
   - 用 5 秒超时 + abandon 掩盖 `PendingSlotCount` 不归零，导致关闭“成功”但请求和
     缓冲泄漏；
   - `DiskFreeQueuedState` 重置队列却不完成 posted 批 owner；
   - `InFlight != 0` 的写批被提前完成；排水片段与 cleanup 完成 SRB 的竞态；
   - `RemoveAllDisks` 缺少 `LifecycleBusy`，旧实例 sweep 作用到新实例；
   - `TimeoutMs == 0` 是立即轮询，不是无限等待；
   - 完成请求前必须同时检查 `DirectCopiesPending` 和 `DrainFragments`；
   - 不要在 release 里加超时兜底或“可用性优先”的泄漏开关。
   每条写“现象、根因、修复位置、以后改这里必须守住什么”。
5. **不是缺陷的论证**：对以下质疑逐条给出论证和“什么才算真缺陷”的证据门槛：
   - “release 没有超时，可能永久挂起”：单独不构成缺陷；必须指出 `I2`/`I4`/`I7`
     哪条被破坏，并给出 cleanup 不返回或计数无法归零的代码路径/复现；
   - “debug bugcheck 不在 release 开启”：有意为之；release 不因内部断言崩溃，
     debug 是检测工具。只有 debug 在健康关闭上误报，或 release 静默泄漏/踩内存，
     才算缺陷；
   - “App 无法恢复/必须断电”：有意为之；恢复性让位于不掩盖、不破坏内存。只有正常
     关闭在没有违约的情况下挂起，才算缺陷；
   - “删除 abandon 后请求不再被完成”：失败路径改为 debug bugcheck / release 硬挂；
     如果代码仍在 owner 未结清时完成请求，才是缺陷（`I1`）；
   - “5 秒预算还在”：只是 debug 检测窗口；release 用它做兜底才是缺陷；
   - “sweep 可能漏掉某类批”：必须指出具体队列或 owner 没有被覆盖；指出即真缺陷
     （`I2`）。
6. **审计基线**：后续审计先读本文档和 `docs/validation/审计复核索引.md`；关闭路径的
   问题必须引用不变式编号、给出触发条件或代码路径。只有“没有超时”“可能挂起”
   “无法恢复”而没有不变式证据的，按审计工作流第 6.1 节第 4 类处理：契约已存在，
   不改代码，不重复上报。若审计认为不变式本身不成立，需要提出新的不变式和反例，
   进入设计决策，不当作普通缺陷修复。
7. **变更规则**：任何改动如果改变承诺、不变式或失败语义，必须在同一提交更新本文档和
   审计索引；不允许代码先改、契约后补，或两处说法并存。

## 测试工作

| 注入 / 场景 | 期望 |
| --- | --- |
| 正常挂载、读写、卸载（cache on/off，压缩 on/off） | 不触发断言，计数归零，性能在 ±5% 内 |
| 清理阶段延迟超过 debug 预算 | debug bugcheck，reason=cleanup timeout，快照 stage 和 remainingMs 正确 |
| slot 完成延迟或丢弃 | debug 清理后短验证失败，bugcheck，reason=slot 未结清，`PendingSlotCount > 0` |
| in-flight 请求未退出 | debug bugcheck，reason=in-flight 超时，`InFlightRequestCount > 0` |
| runtime stop 超时 | debug bugcheck，reason=stop timeout，`ActiveCount > 0` |
| deactivate 与 sweep 之间插入 CreateDisk | 修复后新实例不丢请求，不触发断言；修复前应能稳定复现竞态 |
| eject / reset / abort 与关闭交叉 | 正常完成或按对应 reason bugcheck，不出现静默 pending |
| 客户端进程在关闭中途退出 | 走 watchdog 关闭，正常或按 reason bugcheck，快照 Source=watchdog |
| release 构建带测试钩子配置 | 钩子被忽略，行为与无配置一致 |
| release 清理卡死（一次性，快照/可丢弃 VM） | 控制设备打不开、App 退不掉、重启卡住；断电恢复。只验证一次，确认没有超时兜底和泄漏分支 |

- 契约文档与代码一致性检查：逐条核对 `I1`-`I9` 是否有对应的 debug 检查或压测项，
  不成立的条目要么补检查，要么在文档里说明为什么不需要；文档里的 reason/stage 枚举
  必须和快照字段、日志字符串一致。
- 审计基线检查：把第四轮 P1-3 和本轮新增的“不是缺陷”条目逐条对照
  `docs/validation/审计复核索引.md`，确认落点、检查方法和“不重复上报”的写法完整。
- Driver Verifier：Special Pool、Pool Tracking、Force IRQL Checking、Deadlock
  Detection，加 WDF Verifier；每项注入至少 20 轮，正常路径至少 200 轮挂载/卸载循环。
- 每轮记录：是否 bugcheck、reason、快照字段、dump 路径、池和句柄计数。
- 性能回归按 `docs/development/performance-metrics.md`：2 GiB 网络盘识别、512 MiB
  顺序写/读（cache/direct）、4K 随机读写；与当前 HEAD 对比。
- dump 解码演练：至少用一次注入 dump 走完 `!analyze -v` + 快照字段解析，确认支持人员
  能定位到具体 stage 和计数。
- 验收门槛：正常路径零误报；所有 debug 注入项都命中正确 reason；修复生命周期竞态后
  并发 CreateDisk/RemoveAllDisks 不丢请求；release 硬挂确认一次；删除 abandon 后正常
  矩阵和注入矩阵重跑通过；契约文档和审计索引完成并逐条对上代码。

## 开发原则

1. **极简核心**：只保留“等到 owner 结清”这一条关闭路径；debug 加检查，release 不加
   任何策略开关、兜底分支或第二套超时行为。测试钩子只服务本轮验证，release 不编译。
2. **激进更新**：abandon 直接删除，不保留“超时泄漏”和“fail-fast”两条生产路径并存；
   旧注释、旧文档、旧 reason 一并替换，不做兼容分支。
3. **单一来源**：关闭结果只由 KMDF 关闭流程持有；SCSI 只报告 sweep 结果和自身队列
   状态，不复制一份关闭状态。不变量检查读取现有计数，不新增镜像账本。关闭契约只写在
   `close-invariants.md`，`concurrency.md`、README 和测试文档只链接，不复制正文。
4. **边界检查**：不变量检查放在关闭阶段边界（SCSI sweep 末尾、KMDF 清理返回后），
   数据面热路径不加检查；debug 钩子的输入在读取入口一次校验并打印，内部不重复判断。
5. **结构重构与层次依赖**：如果 `session.c` 因等待、验证和快照继续变大，把关闭路径拆成
   `session/close/` 下的阶段、验证、快照小组件，按 C 目录规则用“目录 + 文件”承接组件
   边界，不只是在原文件里继续加函数；依赖保持从关闭编排指向底层能力。
6. **删除优先**：先删 `ControlAbandonAsyncSlotRequest`、`ControlTransportRuntimeAbandon*`、
   abandon 专用的 runtime 保留和注释，再考虑新增检查；删除“有界泄漏”“超时兜底”的旧
   说法。新增快照前先确认现有计数和队列足够表达不变量，不重复造状态。
7. **测试覆盖**：按“测试工作”的表覆盖清理超时、slot 丢失、in-flight 残留、runtime
   stop 超时、并发 CreateDisk/RemoveAllDisks、eject/reset 交叉、客户端中途退出，以及
   release 硬挂确认；不只跑正常挂载/卸载 happy path。每条安全不变式至少有一个 debug
   检查或压测项对应。
8. **文档跟随实现**：实现后同步 `concurrency.md` 的关闭语义、`driver/README.md` 的
   长期规则、`driver/testing.md` 的 Verifier 和注入矩阵；写清 debug bugcheck code、
   参数、快照字段和 dump 开启方式，以及 release 硬挂的已知症状；新增
   `close-invariants.md` 作为承诺、安全不变式、踩坑约束和“不是缺陷”论证的单一来源；
   同步审计复核索引的落点和检查方法；删除已经失效的 abandon 描述，不让文档保留两套
   说法。
9. **语言风格**：沿用“关闭预算、owner、sweep、slot、runtime、bugcheck、快照”等现有
   术语；每条注释和文档写清谁在什么阶段做什么、失败后观察到什么结果，不写“增强
   健壮性”“处理异常”这类无法执行的表述。不变式写成可检查的陈述，例如“清理返回后
   `PendingSlotCount` 必须为 0”，不写“关闭过程应当安全”。

轮次级约束：本轮只改内核关闭路径和验证手段，不改 App 协议、不改方案 C 的结果区、
不改数据面性能参数；提交前必须同时给出 debug 正常矩阵、debug 注入矩阵和一次 release
硬挂确认的结果。契约文档和审计索引必须和代码在同一轮提交，不能留到下一轮补。
