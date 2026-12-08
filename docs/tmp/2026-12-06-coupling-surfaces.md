# 第六轮审计复核：需要重设计的耦合面

按[审计工作流 §6.7](../../development/audit-workflow.md) 的耦合核对流程，把第六轮复核里
"只改一侧就会在另一侧产生新缺陷"的条目按**耦合面**归并。每个耦合面列出参与组件、
耦合机制、单侧修复的后果，以及重设计必须一起定的事。

范围只有 `windows/YumeDiskKMDF` 与 `windows/YumeDiskSCSI`。

## C1 拆除语义 × 在飞媒体访问

**参与**：SCSI 生命周期作业（`core/job.c` 的 remove/removeAll）× 媒体 worker 与写 ack
结算（`media/worker.c`、`queue/write/ack/settle.c`）× 直连端点准入（`control/control.c`
的 `ControlEndpointClosing`）。

**耦合机制**：拆除只"结算 pending"，而真正在碰介质的是三样东西——媒体 worker 队列里
已 `Started` 的请求、`DirectCopyRequests` 里的锁外拷贝、以及正在进入的直连提交。这三样
都不认"target 已被移除"这个事实，它们只认自己的队列与标志。reset 路径有一套完整闸门
（暂停直写 → 取水位 → 取消媒体队列 → 等拷贝结束），remove 只做了第一半步。

**单侧修复的后果**：

- 只改拆除（把 reset 的闸门套到 remove）：remove 要等 DIRECT 拷贝落地，而拷贝等宿主 ack
  → **控制面的 remove 从有界完成变成可能无界**，违反 `lifecycle-guarantees.md` 的
  "受理即有界完成"。
- 只改媒体侧（remove 时给请求置 `Aborted`）：已经进入 `CopyLock` 的那一笔拦不住；pending
  里的 DIRECT ACK 请求只被 `DiskReleaseWriteRequest` 放掉，拷贝照旧继续。
- 只改准入（remove 时关端点）：在飞的拷贝和媒体请求一个都不少。

**重设计要一起定**：拆除的语义是"取消在飞访问"还是"等完在飞访问"。控制面只能选前者：
关闭准入 → 标记中止 → **等驱动自己的临界区退出**（`CopyLock`，有界）→ 完成 SRB；
绝不等数据落地。等待的对象从"宿主的 ack"换成"驱动自己的锁退出"，这是唯一能让拆除保持
有界又不破坏介质一致性的做法。

## C2 关闭准入 × 作业槽

**参与**：KMDF 关闭链（`session/session.c` 的 `ControlSessionCloseOwner`）× SCSI 准入
（`control/control.c` 的 `DiskClaimSessionLocked` / `ControlEndpointClosing`）× 作业槽
（`core/job.c` 的 `DiskAllocJob` / `DiskSubmitJob`）。

**耦合机制**：关闭靠**一条命令**完成清扫，而这条命令现在排在作业槽里，可以确定地被拒
（队列满 64、`JobStop`、worker 已退）。KMDF 侧 `(VOID)` 丢弃结果，随后无条件等
`PendingSlotCount` 归零——而 posted 读写批只有这次清扫能完成。

**单侧修复的后果**：

- 只改 KMDF（处理拒绝）：关闭没有失败出口（`AkClose` 是 `VOID`，file cleanup 退不了），
  拿到错误也只能继续等 → 还是挂死。
- 只改 SCSI（预留作业槽）：worker 已停（适配器卸载）时预留也没用。
- 只改准入（原子化）：准入原子化解决的是"清扫之后还能建盘"（C5），不解决"清扫没执行"。

**重设计要一起定**：关闭路径调用的命令必须**不可拒绝**。可选形态：为带 close 标志的
清扫预留槽位；或让清扫走 miniport 的同步路径不排队；或让 posted 批在 close 时不依赖
清扫完成。三条选一条，另外两条的代码要删掉——现在三条路径同时存在。

## C3 SRB 所有权 × 平台超时

**参与**：KMDF miniport 层（`transport/miniport/miniport.c` 设置 `SRB_IO_CONTROL.Timeout`
并同步等 IOCTL）× SCSI 作业槽（`core/job.c` 持有 `Job->Srb` 到 worker 完成）× StorPort
的 SRB 超时契约。

**耦合机制**：KMDF 假定"这笔 SRB 会在平台超时之前完成"，SCSI 假定"我持有 SRB 多久都行"。
两个假定都写在各自的注释里，谁都没错，拼在一起就是矛盾：作业槽可以合法地排队超过 3600 秒。

**单侧修复的后果**：

- 只改 KMDF（不设平台超时）：从"可能二次完成"变成"永久硬挂"——符合 no-return 契约，
  但和 `lifecycle-guarantees.md` §4.10 写的"端口先超时=重复完成"自相矛盾，要一起改口径。
- 只改 SCSI（入队时复制数据、放弃 SRB 所有权）：作业模型从"持 SRB"变成"持副本"，
  `DiskCompleteJobSrb`、`RunningJobKind`、取消路径全部要跟着改。
- 不动（现状）：超过 3600 秒的排队会撞上平台超时，二次完成。

**重设计要一起定**：作业槽是"在超时内完成"还是"不持有 SRB"。选前者要给排队时间一个
上界（例如队列深度 × 单作业上界 < `TimeOutValue`）；选后者要把消息在提交时复制出来，
SRB 由提交路径同步完成。

## C4 EventId 身份空间 × 会话/实例

**参与**：adapter 级 `NextEventId`（`control/control.c` 的 RemoveAll/Attach 清零、
`queue/lifecycle/target/state.c` 的队列复位）× ack 匹配（`queue/read/read.c`、
`queue/write/request/request.c`）× 水位（`flush/runner.c`、`direct_copy/watermark.c`）。

**耦合机制**：EventId 同时是"ack 的键"和"水位的刻度"。它会在四处被清零，而清零前不检查
队列是否为空；清零后新请求从 1 重新编号，与旧请求重合。

**单侧修复的后果**：

- 只改编号（不归零）：水位仍然按 EventId 单调推理，reset/attach 的语义变了但没人检查。
- 只改 ack 键（加 session/实例）：水位仍比较裸 EventId，跨会话的水位会误判。
- 只改水位：ack 仍会命中旧请求。

**重设计要一起定**：EventId 是"adapter 生命周期单调"还是"每个会话一代"。选前者就要
禁止清零并给 attach/reset 一条"旧请求必须先有确定出口"的规则；选后者就要让**所有**消费
EventId 的地方（ack、水位、reset 过滤）都带上代次。

## C5 关闭后的准入原子性

**参与**：SCSI 准入（闸门检查 + `DiskClaimSessionLocked` + 作业入队）× 作业执行体 ×
KMDF 的清扫顺序。

**耦合机制**：闸门检查、认领会话、作业入队是三步，不在同一临界区；作业串行只决定执行
顺序，不决定准入顺序。所以"Create 通过闸门 → 清扫入队 → Create 入队"是可能的，结果
清扫先执行、Create 后执行，会话关闭后 target 又被建成 Ready。

**单侧修复的后果**：

- 只改准入（三步合一）：需要一把同时挡住 PASSIVE 作业执行和 DISPATCH 准入的锁，
  容易把 `HwStartIo` 拖进等待。
- 只改执行体（复查 `ControlEndpointClosing`）：能挡住"关闭后建盘"，但挡不住"清扫被
  排在 Create 之后"这个顺序问题本身。

**重设计要一起定**：准入的原子边界。建议单独引入一个极短的"准入状态"（会话是否关闭 +
是否允许入队），它只保护判定与入队，不保护作业执行；作业执行体在开始前再复查一次。
这把锁不能复用作业锁，也不能跨 PASSIVE 等待。

## C6 端点归属 × 会话

**参与**：KMDF miniport attach/detach（`transport/miniport/miniport.c`）× SCSI 控制端点
（`control/control.c` 的单一 `ControlCompletionRoutine`）× 会话开闭。

**耦合机制**：端点是**设备级**的，不是会话级的；attach 失败时 SCSI 已经注册了端点但 KMDF
判失败，不会去 detach；detach 不校验会话号或代次，旧会话的迟到 detach 会清掉新会话的端点；
关闭链又把 detach 的失败 `(VOID)` 丢掉。

**单侧修复的后果**：

- 只改 KMDF（失败也 detach）：可能 detach 掉**新会话**刚注册的端点（因为没有代次）。
- 只改 SCSI（加代次）：KMDF 不知道代次，attach/detach 的消息里没有这个字段。
- 只改关闭链（处理 detach 失败）：关闭没有失败出口，处理了也无处上报。

**重设计要一起定**：端点 = (session, generation)。协议加代次字段；attach 返回代次，
detach 带代次且幂等；失败 attach 用同一代次撤销；关闭链的 detach 失败成为会话级确定状态
（例如"端点泄漏，拒绝新会话直到适配器重置"），而不是被丢弃。

## C7 准入原子性 × runtime 引用

**参与**：KMDF 同步准入（`ControlSessionAcquire`）× 数据面准入
（`ControlSessionAcquireSlot`）× transport runtime 的引用（`transport/runtime.c`）。

**耦合机制**：数据面准入是"检查 → 取引用 → 复查"，同步准入是"锁内检查 → 取引用"（无复查）；
runtime 的"检查状态 + 取引用"本身也是两步。三条准入路径，两种模式，一处还是两步。

**单侧修复的后果**：

- 只改同步准入（补复查）：runtime 的 check+ref 仍然不是原子，UAF 窗口还在。
- 只改 runtime（原子 acquire）：同步准入仍会在关闭开始后受理命令。
- 只改关闭（先 drain 再置状态）：顺序一变，前面两处又暴露。

**重设计要一起定**：一个准入原语——"给我一个引用，或者告诉我已关闭"——同步路径、数据面、
runtime 三处都用它。它内部负责状态判定与引用计数的原子性，调用方不再自己拼。

## C8 两条传输路径的语义差异

**参与**：KMDF 的 IOCTL 代理（`ControlProxyMessage` / `ControlProxyCommand`）× 直连端点
（`SubmitRoutine`）× 命令表（哪些命令走哪条）。

**耦合机制**：`ReadBatch`/`WriteBatch`/`PostEventSlot` 走直连端点（异步、PASSIVE、
缓冲区是提交进程的），其余走同步 IOCTL（阻塞、可能 DISPATCH）。两条路径的错误码、
IRQL、缓冲有效期都不同，而文档把它们写成同一套。

**单侧修复的后果**：

- 只改错误码（K2-09）：统一成 `NOT_READY` 会让同步路径的调用方改变重试行为。
- 只改命令归属（把某条命令挪到另一条路径）：IRQL 和缓冲有效期立刻变，`settle.c` 里
  "本函数跑在 PASSIVE" 的前提就没了。
- 只改文档：代码里的两套行为仍在。

**重设计要一起定**：一张"每命令一行"的表——走哪条路径、什么 IRQL、缓冲谁持有、有效期
到哪一刻、错误码怎么映射。两条路径的实现都要按这张表收敛，不能各自定义。

## C9 文档事实 × 代码事实

**参与**：协议文档（`io-lifecycle.md`、`command-set.md`、`concurrency.md`、`architecture.md`）
× 代码。

**耦合机制**：同一事实在多处被定义，且已经出现互相矛盾的版本（`OpenLock` 已删除但文档还在写；
ACK 地址字段文档说 proxy 覆盖、代码是应用填；detach 说走 `DetachRoutine`、代码走独立命令）。

**单侧修复的后果**：

- 只改代码去迎合文档：`ProbeFor*` 那次就是按文档"应该校验"改的，结果整条数据面挂掉。
- 只改文档：代码里的旧分支仍在，下一轮审计会再报一次。

**重设计要一起定**：每个事实只有一个权威位置，其余位置只放链接。已经踩过的坑
（ACK 指针）证明：**改代码之前先确认文档写的是不是产品意图**，而不是"文档写了所以要改代码"。

## 极大化：这些面其实是一个面

按[审计工作流 §6.7「耦合面必须是极大的」](../../development/audit-workflow.md) 的连通分量判据，
把上面九节里的"机制节点"列出来连边：

| 节点 | 说明 |
| --- | --- |
| ① 作业槽 | `core/job.c` 的提交/执行/在跑标记/队列深度/停止 |
| ② 生命周期执行体 | create / remove / removeAll 的实际动作 |
| ③ 媒体 worker 与媒体队列 | `Started` / `Aborted` / `CopyLock` |
| ④ DIRECT 拷贝结算 | `settle.c` 的位图、`FinalStatus`、`DirectCopyRequests` |
| ⑤ 写批填充与引用 | `fill.c` 的片段、`ReferenceCount`、摘队 |
| ⑥ flush worker 与水位 | `runner.c` / `drain.c` / `barrier.c` |
| ⑦ EventId 身份 | 计数器、ack 匹配、水位刻度 |
| ⑧ SCSI 准入与会话认领 | `DiskClaimSessionLocked`、`ControlEndpointClosing` |
| ⑨ 直连端点 | `SubmitRoutine`、`ControlCompletionRoutine` |
| ⑩ KMDF miniport 传输 | attach/detach、SRB 发送、`Timeout` |
| ⑪ KMDF 会话关闭 | close owner、drain、watchdog |
| ⑫ transport runtime 引用 | `ActiveCount` 的取与放 |

边（只改一侧会在另一侧产生新缺陷）：

```text
①--②   作业执行生命周期动作
①--⑧   准入把作业入队；关闭闸门
①--⑩   作业持 SRB 跨过平台超时            （C3）
②--③   拆除 vs 媒体 worker 在飞           （C1）
②--④   拆除 vs DIRECT 拷贝在飞            （C1）
②--⑨   拆除 vs 直连提交                   （C1）
④--⑤   共享 request 引用与位图             （S2-004）
④--⑦   ack 按 EventId 命中
⑤--⑦   片段序号与 EventId
⑥--⑦   水位按 EventId 比较                （C4）
⑥--④   屏障等 DirectCopyRequests           （A1 的修法）
⑧--⑨   端点关闭闸门
⑨--⑩   端点注册跨两个驱动                 （C6）
⑩--⑪   关闭 drain 与 detach               （C2）
⑪--⑫   关闭 drain ActiveCount             （C7）
⑪--⑧   关闭置会话状态                     （C2/C5）
⑫--⑩   runtime 引用 miniport
```

从 ① 出发能到 ②③④⑤⑥⑦⑧⑨⑩⑪⑫ 全部节点：**十二个节点是一个连通分量。**

所以 C1–C8 不是八个耦合面，**是同一个极大耦合面**。中间任何"先修 C2 再修 C1"的拆分都不成立：
C2 的作业槽就是 C1 的执行体，C1 的拆除又是 C3 的 SRB 持有者，C3 的传输层又是 C6 的端点归属方。

这也解释了实证：`4dbf9852` 一次改动横跨 ①②③⑧⑨⑩⑪，于是同一次提交里长出六条新缺陷。
**不是那次改得多，是那块本来就是一个整体。**

### 极大耦合面的范围

> **SCSI 生命周期与拆除 × 媒体在飞访问 × DIRECT 结算 × 准入 × 端点归属 × KMDF 传输与会话关闭**

重设计的对象是这一整块，不是其中某一节。

### 唯一合法的拆分是时间，不是范围

不能按"先 C2、再 C1"拆范围。只能按**阶段**拆：每一阶段结束时，这个极大面必须整体自洽
（每个状态一个持有者、每个等待一个推进方、每个准入一个原子边界），下一阶段在同一套骨架上扩展。
把某一节单独拎出来改，就是把矛盾从一处搬到另一处——前五轮的形态。

### 不属于这个面的

- **C9 文档 × 代码**：文档不是机制节点，按单一来源处理，不进耦合图。
- **可以按条目直接修的七条**：S1-01（加法回绕）、K1-01（section 句柄竞态）、K1-02（内核指针
  落进输出）、K1-15（自旋锁内 64 KB 清零）、S2-001（GroupId 哨兵）、S2-005（解引用前校验）、
  K1-14（入口校验缺失）。它们各自只涉及一个节点内部，不产生跨节点新缺陷。

## 汇总

| 项 | 结论 |
| --- | --- |
| C1–C8 | **一个极大耦合面**，十二个节点，必须整体重设计 |
| C9 | 文档收敛，不进耦合图 |
| 七条单点条目 | 可按条目直接修 |
| 重设计顺序 | 只能按阶段拆，不能按范围拆 |
