# 运行约束

## 定位

本文描述 cache 实现时必须遵守的内部运行约束，包括 `pre_write` / temp 生命周期、slot 计数、worker 推进顺序、reader token、锁和 I/O 边界。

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
- `temp_slots` 当前只约束 `Alive` temp 数，包括 `spilled_dirty` 和 `resident_temp`
- `temp_io_parallelism` 当前只约束 send worker 数，也就是 `Alive temp -> right.write_at` 的并发
- 需要新建 `Alive temp` 的路径，会按 `live_count + pending slot claim < temp_slots` 判定能否继续
- `DeadPendingDelete` 一成立就从 `Alive` 预算移出
- `temp.delete` 只做物理收尾，不参与 `temp_slots` 准入，也不参与 `temp_io_parallelism` 准入
- 前台 `spilled_dirty` reader token 不参与 `temp_slots` 准入

`memory` backend 下没有真实 temp 文件，但仍沿用同一套块索引和 slot 语义。

这版明确不做：

- WAL
- 崩溃恢复 replay
- 重启后的脏数据恢复

因此，启动时可以直接清理旧 temp；清理失败只记日志，不把挂载失败扩散出去。

## pre_write 约束

`pre_write` 是当前冷写 miss 的第一承接层，不是 resident 的附属字段，也不是 temp 的前置真假态。

它只承接下面这一类写：

- `resident miss + authoritative temp miss`

这里的 authoritative temp，当前只指：

- `spilled_dirty(Alive)`

`DeadPendingDelete` 不再视为可命中的 authoritative temp；如果同块仍有 `pre_write`，后续请求应转由 `pre_write` 路径处理。

当前 `pre_write` 必须遵守下面这些边界：

- `pre_write` 只维护：
  - staging buffer
  - covered ranges
  - `first_write_at`
  - lifecycle
  - reservation
- `pre_write` 不直接改 resident 内部状态
- `pre_write` 不直接改 temp lifecycle catalog
- `pre_write -> resident` / `pre_write -> temp` 的真正 handoff 一律回到 `cache/orchestration/transitions`

当前生命周期固定为：

- `OpenPartial`
- `FullPendingPromote`
- `ReservedForReadMaterialize`
- `ReservedForTempDrain`

配置约束固定为：

- `pre_write_slots`
  - 按元素个数控上限
  - 小于等于 `0` 直接视为非法配置
- `pre_write_ttl`
  - 小于 `100ms` 统一归一化到 `100ms`

时间语义固定为：

- `pre_write` 的老化基准使用 `first_write_at`
- 后续同块合并写不会重置老化起点

容量语义固定为：

- 命中已有 `pre_write` 元素的合并写，不受 `pre_write_slots` 满限制
- 只有需要新建 `pre_write` 元素的冷写，才会受 `pre_write_slots` 背压
- 若元素已满整块但 temp 预算不足，当前实现允许它继续留在 `pre_write`

## temp slot 约束

temp 上限当前按 slot 控制，不按总字节数控制。

原因是：

- 每个 temp 本来就对应一个整块 snapshot
- 块大小本身由配置决定，不需要再靠 temp 总字节数做第二层对齐控制
- slot 更适合表达 authoritative temp 数

建议始终把 temp 看成一种离散 slot 资源，而不是连续容量池。

当前 `active_temp_ops` 不等于 slot 占用数：

- `SnapshotWrite` 里只有会新建 `Alive temp` 的 pending slot claim 才计入 `temp_slots`
- `Flush` 不额外占 `temp_slots`，它只表示该块已有 send job 在运行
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
- `pre_write` 已满，且当前冷写需要新建元素
  - 先触发最老元素 drain job
  - 若 drain 也拿不到 temp 预算，再等待

这里的“temp 已满”只按 `Alive temp` slot 预算判断，不再把 send 并发混成前台背压条件。

当前独立 `cache/` crate 的实现口径是：

- 只有真正卡在 `dirty victim + temp 满` 的 miss 会进入等待
- `read hit` / `write hit` 不会因为别的 miss 在排队而被连带阻塞
- `DeadPendingDelete` 释放 slot 后，等待中的 miss 可以被唤醒并重新判定状态
- 物理 delete 完成不是释放 slot 的前置条件
- 如果缓存正在停止，等待中的 miss 会直接退出

这里需要特别补一条 `pre_write` 当前真实口径：

- 满整块 `pre_write` 立即 promote 失败时
  - 前台写不会因此回报失败
  - 该块继续保留在 `pre_write`
  - 后续仍可被同块写继续合并，或被读/worker 物化推进

## worker 调度约束

当前后台运行时固定拆成三类角色：

- `scheduler worker`
  - 只做动作选择和 job 派发
- `executor workers`
  - 只做 snapshot、drain、materialize、temp install、remote load、delete
- `send workers`
  - 只做 `Alive temp -> right.write_at`
  - 数量直接取 `temp_io_parallelism`

当前动作选择顺序固定为：

1. 先 delete 已退休且可删除的 temp
2. 再 send 已经存在的 `Alive` temp
3. 在 scan tick 或强制 flush 时，再 drain `pre_write`
4. 在 scan tick 或强制 flush 时，最后才为 resident dirty 新建 snapshot temp

其中：

- send 只选择 `Alive` 的 `spilled_dirty` 或 `resident_temp`
- delete 只选择 `DeadPendingDelete` 且没有旧 reader / active op 的 temp
- `pre_write` drain 会优先处理：
  - 已满整块的元素
  - 然后才是超过 `pre_write_ttl` 的 partial 元素
- resident dirty snapshot 受 `Alive temp` slot 预算约束，但不再复用 `temp_io_parallelism`

这条规则的目的，是把 send、producer 和 delete 拆开，避免后台扫描长期挤占已有 temp 的发送推进。

如果已经有前台 miss 在等待 dirty eviction temp slot，scheduler 不再为 resident dirty 新建 snapshot；但仍会继续 send 已有 temp，并清理由 `DeadPendingDelete` 进入的 retired temp。

scan 路径不是“只做一个动作就睡回去”，而是：

- 只要当前 scan 窗口仍有效
- 且还能选出可执行 producer 动作
- 就持续派发，直到本轮没有可做项为止

## temp 占用约束

同一块 temp 的后台操作由 `active_temp_ops` 串行化。

当前实现里，`active_temp_ops` 主要覆盖三类 worker / snapshot 动作：

- snapshot write
- worker flush
- retired temp delete

这些生命周期状态不属于 temp backend。backend 只执行 I/O，worker 执行完 I/O 后必须回到 transition 口提交完成态。

当前执行边界固定为：

- 前台读写只允许：
  - touched 计算
  - resident 命中 copy / patch
  - `pre_write` 纯内存 merge
  - reservation / waiter / enqueue / retry
- 前台不直接执行：
  - `temp.write_block`
  - `temp.read_block`
  - `temp.remove_block`
  - `right.read_at`
  - `right.write_at`
- 上述同步重 I/O 一律经过 `cache/execution`，并统一受 `HeavyIoGate(global / temp_local / right)` 预算控制

其中需要区分两条前台语义：

- snapshot write 期间，temp 内容尚未形成权威副本，同块前台请求等待状态变化后重新判定
- worker flush 期间，`spilled_dirty(Alive)` 仍然允许前台 read miss / write miss 通过 temp 路径取数
- delete 只在 `DeadPendingDelete` 且 reader token 清空后执行

reader token 只保护正在进行的 temp 读 job：

- token 在锁内登记，temp read 在 worker 执行层落地
- 读完到请求私有 buffer 后释放 token
- delete 必须等 `DeadPendingDelete` 且 reader token 清空后才能执行

当前对 `spilled_dirty(Alive)` 的前台可见语义是：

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

`pre_write` 与 temp 的交界口径固定为：

- `pre_write -> temp` 使用 `SnapshotWrite` 占用 `Alive temp` slot claim，但不复用 `temp_io_parallelism`
- promote 成功后，authoritative ownership 从 `pre_write` 切到 `spilled_dirty(Alive)`
- promote 失败后，reservation 会被取消，块继续回到 `pre_write`
- `pre_write` 可以安全复用同块已经退休且无 reader 的 `DeadPendingDelete` temp 文件位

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

`flush_and_wait()` 当前会：

- 设置强制 flush 标志
- 让 worker 把 `pre_write` 的到龄门槛压成 `0`
- 等待 resident、pre_write、temp 和 waiters 一起进入静稳

`Drop / stop` 当前不会保证：

- resident dirty 全部刷空
- temp 全部 flush 完
- `pre_write` 全部 drain 完

它现在的真实语义只是：

- 置 `stop_requested`
- 唤醒等待者
- 等正在运行中的 worker 当前动作结束后退出

## 一致性语义

当前模型依赖一个前提：

- 写端唯一

在这个前提下，可以接受下面两条语义：

- `write_locked()` 成功，只表示本地缓存已接受写入
- 只要块还停留在 resident dirty、`pre_write`，或者尚未形成可落远端的 temp snapshot，这批写就不是 crash-safe

所以这版缓存的目标是“尽快同步”，不是“写返回即远端持久化”。

## 后续性能回归

更细的性能回归口径见 [性能指标](./perf.md)。
