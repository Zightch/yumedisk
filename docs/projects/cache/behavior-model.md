# 行为模型

## 定位

本文描述 cache 对前台读写请求呈现出来的行为模型，包括块映射、resident 命中、temp 命中、miss、淘汰和 flush 对外可见语义。

本文不展开 worker 调度、`temp_slots` 计数、reader token、delete 前置条件等实现约束；这些内容统一放在 [运行约束](./runtime-constraints.md)。

本文也不单独展开“谁会阻塞谁、哪些只是 best-effort 退让”的阻塞链口径；这些内容统一放在 [阻塞模型](./blocking-model.md)。

## 块模型

当前 `rw` 缓存的结构主线固定理解为：

- 左侧接 `BackendRust`
- 先做触达块计算
- 再由 `cache/orchestration` 做动作选择和状态迁移提交
- `cache/state` 承载 resident、temp lifecycle catalog、waiter 和 action 类型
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
    - 直接按普通 miss 从右侧补整块
- 两边都 miss
  - 发 aligned read，把整块装入 resident

同一块在 `Loading` 期间不重复发远端读，后续同块请求只等待已有加载完成。

## 写行为

写策略的核心只有一句话：

- 写 miss 先补整块，再打 patch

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
    - 先拿完整块
    - 再按顺序应用 patch
  - 最终把块放入 resident dirty

这样可以保证 cache 右侧始终只处理规范整块。

当前还要明确一条边界：

- `temp hit` 语义已经收口
- 非 temp 命中的写 miss 仍按普通完整块视图处理

## 淘汰行为

当前版先把淘汰口径收紧：

- 淘汰只发生在 `read miss / write miss` 需要装入新块时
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
- worker 每轮按“flush 已有 `Alive` temp -> delete 可删 retired temp -> 为 resident dirty 新建 snapshot”的顺序推进
- temp 主要服务 writeback staging；但对 `spilled_dirty(Alive)` 的 resident miss，前台允许临时从 temp 取数
- worker 完成 I/O 后不在自身路径散装改多层状态；completion 统一回到 orchestration transition 口提交

这套规则的重点，是把“正在发送的数据”和“resident 上后续新写的数据”分开管理。

## 后续性能回归

更细的性能回归口径见 [性能指标](./perf.md)。
