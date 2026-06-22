# 行为模型

## 定位

本文描述 cache 对前台读写请求呈现出来的行为模型，包括块映射、resident 命中、temp 命中、miss、淘汰和 flush 对外可见语义。

本文不展开 worker 调度、`temp_slots` 计数、reader token、delete 前置条件等实现约束；这些内容统一放在 [运行约束](./runtime-constraints.md)。

本文也不单独展开“谁会阻塞谁、哪些只是 best-effort 退让”的阻塞链口径；这些内容统一放在 [阻塞模型](./blocking-model.md)。

## 块模型

当前 `rw` 缓存的结构主线固定理解为：

- 左侧接 `BackendRust`
- 先做触达块计算
- 再由 `cache/orchestration` 做动作选择、排队、等待和状态迁移提交
- `cache/execution` 统一承接 `temp/right` 同步重 I/O
- `cache/state` 承载 resident、pre_write、temp lifecycle catalog、waiter 和 action 类型
- `pre_write` 承接 `resident miss + authoritative temp miss` 的冷写块
- temp 主要在 dirty snapshot / spill / flush 时参与；resident miss 命中活着的 `spilled_dirty` 时，也会临时参与 miss 裁决
- 右侧最终落到 `DiskSession / AtIo`

缓存内部只认固定逻辑块：

- 块大小不写死在组件内部，由配置决定
- 块起点固定按当前配置块大小对齐
- 不允许滑动窗口块

一个字节请求进入缓存后，先映射成若干逻辑块，再在块级状态机里推进。

## `2Q` 行为

resident 只维护两条队列：

- `FIFO`
- `LRU`

规则固定如下：

- 新块首次装入 resident，进入 FIFO 尾部
- FIFO 中的块再次命中，提升到 LRU 尾部
- LRU 中的块再次命中，移动到 LRU 尾部

这版不再引入更复杂的多级队列或自适应参数。

## 块状态

单块在缓存里只需要几个核心状态：

- `Missing`
  - resident 和 spilled 都没有
- `Loading`
  - 正在补整块
- `PreWritePartial`
  - 本地已接受局部冷写，但还没形成完整块
- `PreWriteFullPendingPromote`
  - 本地已凑满整块，等待进入 authoritative temp
- `ResidentClean`
  - resident 中有整块，没有脏位
- `ResidentDirty`
  - resident 中有整块，并且带脏位
- `ResidentTempBacked`
  - resident 中仍有块，但 cache state 外层已经有这块的 temp snapshot 在发送或待发送
- `SpilledDirty`
  - resident 中已经没有，temp 是唯一权威副本

这些状态的目标是把读 miss、写 miss、dirty flush 和 dirty eviction 收进同一套块模型。

这里隐含的结构关系是：

- resident 是前台读写命中的主承载层
- `pre_write` 是冷写 miss 的局部覆盖承载层
- temp 是 resident 后侧的 staging 层
- temp 不承担普通前台命中入口，但会承担 `spilled_dirty(Alive)` 的特殊 miss 数据源

## 读行为

读策略很直接：

- resident hit
  - 直接从 resident 取数，并更新 `2Q`
- resident miss + spilled hit
  - 若 `spilled_dirty` 仍是 `Alive`
    - 直接从 temp 取数
    - 只服务当前请求
    - 不安装 resident
  - 若已经进入 `DeadPendingDelete`
    - 不再命中 temp
    - 继续按后续 miss 分支重判
- resident miss + temp miss + `pre_write` hit
  - 若 `pre_write` 已有完整块视图
    - 直接物化整块
  - 若 `pre_write` 仍是不完整块
    - 先 remote read 整块
    - 再应用 `pre_write` 覆盖
  - 物化后安装 resident
  - 本次读从 resident 返回
- resident / temp / pre_write 都 miss
  - 发 aligned read，把整块装入 resident

同一块在 `Loading` 期间不重复发远端读，后续同块请求只等待已有加载完成。

这里再固定一条执行边界：

- 前台读即使需要 temp / remote / `pre_write` 物化，也只会排 job 并等待完成
- 真正的同步重 I/O 统一下沉到 worker 执行层

## 写行为

写策略现在分成两条：

- hot write 直接 patch resident
- cold write 先进入 `pre_write`，只在需要完整块视图时再 remote read

具体落地为：

- resident hit
  - 直接覆盖块内范围
  - 把对应区间标成 dirty
- resident loading
  - 不重复补块
  - 先挂起 patch，等整块回来后统一应用
- resident miss
  - 若命中 `spilled_dirty(Alive)`
    - 先从 temp 取完整块
    - 安装到 resident
    - 再按顺序应用 patch
  - 否则
    - 先把局部写并入 `pre_write`
    - 若该块在 `pre_write` 里仍未满整块
      - 本次写直接完成
      - 不立刻 remote read
    - 若该块在 `pre_write` 里刚好满整块
      - 若 temp 预算可用
        - 立刻排入 `pre_write -> temp` job
      - 若 temp 预算暂时不可用
        - 继续由 `pre_write` 持有完整块视图
    - 若 `pre_write` 已满且当前写需要新建元素
      - 前台会先触发最老元素 drain job，再重试当前写

这样一来：

- 顺序冷写逐步补满整块时，不需要第一笔就 `read-before-write`
- cache 右侧仍然只处理规范整块

当前还要明确一条边界：

- `temp hit` 语义已经收口
- 非 temp 命中的写 miss 仍按普通完整块视图处理
- 前台写即使触发 dirty victim snapshot 或 `pre_write -> temp`，也只排 job 并等待完成态，不直接执行 `temp/right` I/O

## 淘汰行为

当前版先把淘汰口径收紧：

- 淘汰只发生在 `read miss / write miss` 需要装入新块时
- `pre_write` 自身不参与 `2Q` 淘汰，它只在 handoff 时转交给 resident 或 temp
- 周期扫描不会主动淘汰 resident 块

两类 victim 的处理不同：

- clean victim
  - 直接淘汰
  - 不创建 temp
- dirty victim
  - 必须先生成或复用 temp snapshot
  - temp 成为唯一权威副本后，才能离开 resident
- dirty victim 需要新 temp 但 temp 已满
  - miss 在远端拉块前等待 temp slot
  - temp slot 释放后再继续 spill 和补块

前台读命中 `pre_write` 并准备安装 resident 时，也要遵守同一套 resident victim 规则。

如果 dirty 块还没有满足可淘汰条件，就不能把它当作可用 victim。

这条背压只作用于需要新资源的 miss：

- `read hit`
  - 不被阻塞
- `write hit`
  - 不被阻塞

## flush 行为

flush 和淘汰是两件事。

flush 的目的，是把 dirty 数据逐步推向远端；它本身不负责自动淘汰 resident。

当前固定规则：

- 同一块同一时刻只允许一个 resident-temp flush snapshot
- snapshot 发送期间，这块后续新写仍然只改 resident
- temp 成功落盘之后，才能清这次 snapshot 覆盖到的脏位
- flush 成功后 temp 进入 `DeadPendingDelete`，立即释放 slot，但物理删除要等旧 reader 清空
- flush 失败后保留 `Alive` temp 并进入重试
- 后台运行时优先收尾 retired temp，再持续发送已有 `Alive temp`
- scan tick 或强制 flush 到来后，才补派 `pre_write drain` 和 resident snapshot job
- temp 主要服务 writeback staging；但对 `spilled_dirty(Alive)` 的 resident miss，前台允许临时从 temp 取数
- `flush_and_wait()` 会把 `pre_write` 的到龄门槛压到 `0`，强制推进剩余元素
- worker 完成 I/O 后不在自身路径散装改多层状态；completion 统一回到 orchestration transition 口提交

这套规则的重点，是把“正在发送的数据”和“resident 上后续新写的数据”分开管理。

## 后续性能回归

更细的性能回归口径见 [性能指标](./perf.md)。
