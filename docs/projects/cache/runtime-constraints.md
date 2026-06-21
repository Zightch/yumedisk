# 运行约束

## 定位

本文描述 cache 实现时必须遵守的内部运行约束，包括 temp 生命周期、slot 计数、worker 推进顺序、reader token、锁和 I/O 边界。

本文不重复定义前台读写命中、miss、淘汰和 flush 的整体行为；这些内容统一放在 [行为模型](./behavior-model.md)。

本文也不单独承担“阻塞源分类和影响矩阵”的职责；这些内容统一放在 [阻塞模型](./blocking-model.md)。

## temp backend 约束

temp 只服务于缓存内部，不对外暴露协议语义。

它只做两件事：

- resident dirty flush 时承载 snapshot
- dirty eviction 后承载 spilled dirty 的唯一副本

当前正式支持两类 backend：

- `file`
- `memory`

temp backend 和 temp lifecycle catalog 是两件事：

- `temp/` backend 只负责 `write_block / read_block / remove_block`
- `cache/state/temp_catalog` 才负责 `spilled_dirty / resident_temp / active_temp_ops / temp_installing_to_resident`
- 跨 resident 和 temp catalog 的迁移由 `cache/orchestration/transitions` 提交

对 `NetworkMedia` 的正式接线建议里，单盘 temp 根目录固定建议为：

- `<system temp>/yumedisk-network-media/<server_addr>/<remote_disk_id>/`

这个目录层级的目的，是让 temp 文件按网络盘实例隔离：

- `<system temp>`
  - 使用宿主系统临时目录
- `yumedisk-network-media`
  - 作为 `NetworkMedia` 缓存 temp 的固定根命名
- `<server_addr>`
  - 区分不同服务端来源
- `<remote_disk_id>`
  - 区分同一服务端下的不同远端盘

`cache` 组件只使用已经分配到单盘实例的 `temp_dir`，不负责决定更上层目录结构。

`file` backend 下，当前 `cache/` 独立组件里，temp 文件名固定按块索引生成：

- `block-<block_index>.temp`

也就是说，单个块文件的完整建议落点形如：

- `<system temp>/yumedisk-network-media/<server_addr>/<remote_disk_id>/block-<block_index>.temp`

这意味着：

- 同一块始终复用同一个 temp 文件
- `temp_slots` 当前约束两类预算：
  - `Alive` temp 数，包括 `spilled_dirty` 和 `resident_temp`
  - 计入 slot 的 in-flight temp 操作，即 snapshot write 和 flush
- `DeadPendingDelete` 一成立就从 `Alive` 预算移出
- `temp.delete` 只做物理收尾，不参与 `temp_slots` 准入
- 前台 `spilled_dirty` reader token 不参与 `temp_slots` 准入

`memory` backend 下没有真实 temp 文件，但仍沿用同一套块索引和 slot 语义。

这版明确不做：

- WAL
- 崩溃恢复 replay
- 重启后的脏数据恢复

因此，启动时可以直接清理旧 temp；清理失败只记日志，不把挂载失败扩散出去。

## temp slot 约束

temp 上限当前按 slot 控制，不按总字节数控制。

原因是：

- 每个 temp 本来就对应一个整块 snapshot
- 块大小本身由配置决定，不需要再靠 temp 总字节数做第二层对齐控制
- slot 更能同时表达 authoritative temp 数和 temp 推进并发度

建议始终把 temp 看成一种离散 slot 资源，而不是连续容量池。

当前 `active_temp_ops` 不等于 slot 占用数：

- `SnapshotWrite` 和 `Flush` 计入 slot
- `Delete` 不计入 slot
- `DeadPendingDelete` 仍可能等待旧 reader 或 delete 收尾，但不再占用新的写回推进预算

## 背压和排队约束

这版不做全局冻结，只对“需要新资源才能继续”的请求施加背压。

固定规则如下：

- `read hit`
  - 直接放行
- `write hit`
  - 直接放行
- miss 需要新 resident，且 victim 是 clean
  - 直接淘汰并继续
- miss 需要 dirty eviction，且 temp 已满
  - 在远端拉块前阻塞

这里的“temp 已满”按 `Alive temp` 预算判断。若 slot 计数内的 snapshot write / flush 已经满载，请求也会等待状态变化后重新判定。

当前独立 `cache/` crate 的实现口径是：

- 只有真正卡在 `dirty victim + temp 满` 的 miss 会进入等待
- `read hit` / `write hit` 不会因为别的 miss 在排队而被连带阻塞
- `DeadPendingDelete` 释放 slot 后，等待中的 miss 可以被唤醒并重新判定状态
- 物理 delete 完成不是释放 slot 的前置条件
- 如果缓存正在停止，等待中的 miss 会直接退出

## worker 调度约束

worker 只在周期 tick 或强制 flush 请求后做一轮后台推进。

当前动作选择顺序固定为：

1. 先 flush 已经存在的 `Alive` temp
2. 再 delete 已经退休且可删除的 temp
3. 最后才为 resident dirty 新建 snapshot temp

其中：

- flush 只选择 `Alive` 的 `spilled_dirty` 或 `resident_temp`
- delete 只选择 `DeadPendingDelete` 且没有旧 reader / active op 的 temp
- resident dirty snapshot 会同时受 `Alive temp` 预算和 slot 计数内 in-flight 操作限制

这条规则的目的，是避免周期扫描长期抢占 temp slot，导致前台 miss 无法推进。

如果已经有前台 miss 在等待 dirty eviction temp slot，worker 不再为 resident dirty 新建 snapshot；但仍会继续 flush 已经存在的 temp，并清理由 `DeadPendingDelete` 进入的 retired temp。

## temp 占用约束

同一块 temp 的后台操作由 `active_temp_ops` 串行化。

当前实现里，`active_temp_ops` 主要覆盖三类 worker / snapshot 动作：

- snapshot write
- worker flush
- retired temp delete

这些生命周期状态不属于 temp backend。backend 只执行 I/O，worker 和前台路径执行完 I/O 后必须回到 transition 口提交完成态。

其中需要区分两条前台语义：

- snapshot write 期间，temp 内容尚未形成权威副本，同块前台请求等待状态变化后重新判定
- worker flush 期间，`spilled_dirty(Alive)` 仍然允许前台 read miss / write miss 通过 reader token 从 temp 取数
- delete 只在 `DeadPendingDelete` 且 reader token 清空后执行

reader token 只保护正在进行的前台 temp read：

- token 在锁内登记，temp read 在锁外执行
- 读完到前台私有 buffer 后释放 token
- delete 必须等 `DeadPendingDelete` 且 reader token 清空后才能执行

当前前台会在 `spilled_dirty(Alive)` 分支里直接从 temp 读取：

- `read miss + temp hit`
  - 只服务本次读
  - 不安装 resident
- `write miss + temp hit`
  - 从 temp 取完整块
  - 安装 resident
  - 再 patch
- 一旦远端 ACK，对应 temp 进入 `DeadPendingDelete`
  - 立即释放 `Alive temp` slot
  - 新请求不再命中它
  - 已经在死亡前进入读路径的请求允许继续完成
  - 物理删除由 worker 在 reader 清空后收尾

## resident temp snapshot 约束

同一块同一时刻只允许一个 resident-temp flush snapshot。

这版不引入：

- 多 resident-temp snapshot
- 块版本号

原因很直接：

- 当前项目模型已经保证写端唯一
- 单块单 snapshot 足够表达当前需要的并发关系
- 再引入版本号和多快照，只会显著抬高管理复杂度

这条规则也意味着：

- resident 不自己记录 temp 真状态
- snapshot 发送期间，这块后来产生的新写仍然只保留在 resident
- 只有等下一轮 flush，才会生成下一份 snapshot

## dirty bit 清理约束

dirty bit 不能在“准备 flush”时就清掉。

固定规则是：

- 先把 snapshot 可靠写入 temp
- temp 落盘成功后，才清这次 snapshot 覆盖到的脏位

如果 temp 已满或者 temp 落盘失败：

- 脏位保持不变
- 这块继续视为 resident dirty

## 失效和生命周期约束

如果 `DiskSession` 出现 terminal error，缓存层沿用 `NetworkMedia` 的 invalidation 逻辑：

- 触发 invalidation handler
- 停止正常 flush
- 唤醒并结束等待中的阻塞请求
- 剩余 temp 留到 `Drop` 阶段 best-effort 清理

`Drop / eject` 时，这层需要自己兜住退出过程，因为当前 `Media` trait 没有单独的 `flush/close` 边界。

## 一致性语义

当前模型依赖一个前提：

- 写端唯一

在这个前提下，可以接受下面两条语义：

- `write_locked()` 成功，只表示本地缓存已接受写入
- 只要块还停留在 resident dirty、尚未形成 temp snapshot，这批写就不是 crash-safe

所以这版缓存的目标是“尽快同步”，不是“写返回即远端持久化”。

## 后续性能回归

更细的性能回归口径见 [性能指标](./perf.md)。
