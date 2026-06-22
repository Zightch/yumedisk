# cache temp send v1

## 背景

当前 `cache` 的核心问题已经不再是 temp 一致性语义本身，而是：

- 和 `29c74287` 相比，当前实现引入了 `pre_write`
- orchestration 里新增了更多前台同步点、reservation 和 worker 侧混合任务
- `tempio=64` 时，系统更容易被拖进高压状态，表现为明显卡顿

当前讨论范围不再继续扩散到块池、句柄流转或统一块对象模型，而是只收敛到下面两件事：

1. 对比 `29c74287` 与当前实现，找出原本具备的并发能力、以及后来被结构收紧或重前台化的点
2. 明确 temp send 应恢复成什么样的纯 send 模型，以及 `tempio=64` 的目标口径

## 问题收口

这版讨论的核心不是“是否需要更多线程”，而是：

- 在不引入数据不一致的前提下
- 在不破坏并发安全的前提下
- 调整当前结构和调度方式
- 把原本在 `29c74287` 中已经具备的并发能力和重 I/O 承载力恢复回来

因此当前真正要解决的问题是：

- 哪些地方本来可以并行，现在被收成了串行
- 哪些地方本来不该在前台做重 I/O，现在又回到了前台
- 哪些 worker 任务本来应该彼此解耦，现在却被混在同一个预算和调度口里

## `29c74287` 的主模型

`29c74287` 的 `cache` 模型比较简单：

- 没有 `pre_write`
- `read miss`
  - resident hit
  - `spilled_dirty(Alive)` temp hit
  - 否则远端直读
- `write miss`
  - resident hit 直接 patch
  - temp hit 则从 temp 取整块再装 resident
  - 否则直接远端整块读，再 patch

worker 侧只承担三类动作：

- 已存在 temp 的 flush
- retired temp 的 delete
- resident dirty 的 snapshot -> temp

也就是说，旧版虽然也有 temp、snapshot 和 worker，但整体主线更窄：

- 前台路径更直
- worker 动作种类更少
- temp 一旦形成，就主要进入“并发消费 temp”这条路径

## 当前实现相比旧版新增的结构负担

当前实现与 `29c74287` 相比，新增的最大结构差异不是线程数，而是：

### 1. `pre_write`

当前实现新增了 `pre_write` 层，带来了这些变化：

- `resident miss + authoritative temp miss` 的写，不再直接远端补整块，而是先进 `pre_write`
- 读 miss 命中 `pre_write` 时，会前台物化整块并安装 resident
- `pre_write` 满整块、到龄、容量回收时，都可能触发额外的整块形成和 worker handoff

这意味着当前实现相比 `29c74287` 多了新的主链层，而不是只多了一个被动状态表。

### 2. 前台同步点

当前实现新增了多类前台等待点：

- dirty victim snapshot 改成排队给 worker，再等待完成
- foreground `pre_write` drain 改成排队给 worker，再等待完成
- 同块 `pre_write reservation` 会让同块读写等待
- 读 miss 命中 partial `pre_write` 时，会进入更重的物化流程

这些点并不一定都是错误的，但它们显著改变了当前实现的并发气质。

### 3. worker 混合任务

当前 worker 不再只是“消费已有 temp”，还同时承担：

- foreground snapshot
- foreground `pre_write drain`
- expired `pre_write drain`
- temp flush
- retired temp delete
- background resident snapshot

这导致 worker 同时负责：

- 生产 temp
- 消费 temp
- 生命周期收尾

而这三类任务的资源需求和优先级并不相同。

## 当前真正要对比的点

对比 `29c74287` 与当前实现时，不应只盯着线程数，而要重点看下面这些点。

### 1. 哪些路径本来可以并行，现在被收成了串行

重点排查：

- 同块串行是否外溢成跨块串行
- foreground job queue 是否长期压住已有 `Alive temp` 的发送
- `pre_write` 是否把原本普通 miss 链路收成了更重的前台物化 / worker handoff

原则上应保留的只有：

- 同块 snapshot 串行
- 同块 temp install 串行
- 同块 `pre_write reservation` 串行

而不应该额外扩大成：

- A 块的 `pre_write drain` 影响 B 块 temp send
- A 块 foreground snapshot 占住 send 预算，导致别的已有 temp 发不出去

### 2. 哪些重 I/O 本来不在前台，现在回到了前台

这类点是当前结构里最危险的退化来源。

重点排查：

- 读 miss 命中 partial `pre_write` 时的前台整块物化
- temp hit 安装 resident 时的前台整块安装链
- resident admission 被新的 orchestration 边界放大后的等待路径

当前讨论里，需要特别警惕的是：

- `pre_write` 不只是推迟第一笔 cold write 的 remote read
- 它还改变了读 miss 的前台成本结构

### 3. 哪些任务本来应解耦，现在被混在同一个 worker / 预算口里

当前最需要拆的不是“线程本身”，而是职责。

至少要把下面两类任务分开：

- temp send / temp flush to right
- temp 生产侧工作
  - resident snapshot -> temp
  - `pre_write drain -> temp`

否则即使线程数和 `29c74287` 一样，也会因为任务混合导致完全不同的高压行为。

## temp send 的正式目标口径

这版草案先明确 temp send 的正式口径。

temp send 本身应当只和 temp 挂钩。

它的职责固定为：

- 从 `Alive temp` 集合中选择可发送块
- 读取 temp
- 向右侧发送
- 在远端 ACK 后把 temp 置为 `DeadPendingDelete`

它不应该承载：

- `pre_write` 物化
- resident snapshot 形成
- 读 miss
- 写 miss
- 任何前台 install / overlay 行为

也就是说，temp send 本质上应是“纯消费已有 authoritative temp”的路径。

## `tempio=64` 的目标口径

`tempio=64` 当前不应再被理解为“混合 worker 的总并发上限”，而应理解为：

- send worker 的发送并发上限

目标模型应为：

- 直接起 `tempio` 个 send 线程
- 所有线程共享同一个 `Alive temp` 集合
- 谁抢到可发送 temp，谁就立刻执行：
  - `temp.read`
  - `right.write_at`
  - ACK 后 retire

这里的重点不是线程实现形式，而是 send 语义必须收干净：

- send 线程只做 send
- send 预算不再被 `pre_write` drain 或 snapshot write 占用
- 只要有 `Alive temp`，就应尽快并发发走

这版语义应尽量贴近 `29c74287` 的能力边界：

- temp 一旦形成，就由并发 send 路径尽快消费

## 当前实现里需要从 send 侧剥离出去的任务

为了让 `tempio=64` 真正恢复成 send-only，至少需要把下面这些任务从 send 路径预算里剥离：

- resident dirty snapshot -> temp
- foreground dirty victim snapshot -> temp
- foreground `pre_write drain -> temp`
- expired `pre_write drain -> temp`
- retired temp delete

这些任务都可能继续存在，但它们不应再占用 temp send 并发口。

## 讨论重点

这版草案后续的讨论重点固定为：

1. 对比 `29c74287` 与当前实现，逐条列出：
   - 哪些新增同步点是必要的一致性边界
   - 哪些新增同步点只是结构带来的退化
2. 把当前 worker 拆成：
   - temp 生产侧
   - temp send 侧
   - temp delete 收尾
3. 恢复 `tempio=64` 的 send-only 并发模型
4. 在不破坏数据一致性和并发安全的前提下，尽量恢复旧版已有的并发承载力

## 当前结论

这版先收几个明确结论：

- temp send 应当是纯 temp 路径，只负责消费已有 `Alive temp`
- `tempio=64` 的正式目标，应当是“64 路 send 并发”，而不是“64 路混合 worker 并发”
- 当前实现与 `29c74287` 的关键差异，不是线程数，而是：
  - 新增了 `pre_write`
  - 新增了更多前台同步点
  - 把 temp 生产、temp 消费和收尾任务混进了同一套 worker 预算
- 后续需要解决的问题，是在保证一致性和并发安全的前提下，把这些混合耦合拆开，恢复原有并发能力
