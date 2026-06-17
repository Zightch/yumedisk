# cache temp v3 草案

> 状态：已按当前代码落地，本文现作为 temp v3 设计归档保留。
>
> 后续主问题不再是 temp，而是 `cold-chain` 读写，重点是 `cold write miss`。

## 0. 目标

本稿只收 `temp`，不顺手展开整条冷链。

重点只回答 4 个问题：

1. `resident miss` 时，什么时候可以直接从 `temp` 取数
2. `read miss` 和 `write miss` 命中 `temp` 后，行为差异到底是什么
3. 远端回写确认后，`temp` 的“死亡窗口”怎么定义
4. 哪些异步点必须锁外执行，才能避免多重嵌套和死锁

这里额外固定一条预算口径：

- `DeadPendingDelete` 一旦成立，这个 `temp` 元素就应立即释放一个 `temp slot`

## 1. 当时要解决的问题

当时实现里，`resident miss` 命中 `spilled_dirty` 时，固定语义是：

1. 等 worker 把对应 `temp` flush 到右侧
2. flush 完成后
3. 再按普通 miss 从右侧补整块

这个语义能收住结构边界，但有两个直接代价：

- 某块刚 spill 到 `temp`，如果立刻又被前台读/写碰到，当前 miss 会被迫等 flush
- 对写 miss 来说，即使 `temp` 已经持有最新权威整块，当前实现仍会回到远端读

因此这版当时要收的不是“让 `temp` 回到前台命中层”，而是：

- 在 `resident miss` 的特殊分支里
- 把 `temp` 作为临时权威数据源
- 但不让 `temp` 重新承担 resident 的角色

## 2. 基本判断

这版固定接受一个前提：

- `temp` 在存活期间，就是该块当前这一份 snapshot 的权威副本

所以只要 `temp` 还活着：

- 任意并发读都可以直接从它取数
- 不需要先等 flush
- 也不需要先回远端

但一旦远端已经确认这份 `temp` 对应的发送完成：

- 这份 `temp` 的权威身份就结束
- 此后新来的 miss 不再从它取数
- 而是直接按普通 remote miss 处理

因此，核心不是“删不删 temp 文件”，而是：

- 什么时候它还是权威
- 什么时候它已经死亡

## 3. temp hit miss 语义

这版建议把 `resident miss + temp hit` 正式拆成两条路径。

### 3.1 read miss + temp hit

固定语义：

1. 命中活着的 `temp`
2. 直接从 `temp` 读出本次需要的整块或整块视图
3. 只服务当前请求
4. 不落回 `resident`

也就是说：

- `read miss + temp hit` 只是一次前台临时取数
- 不产生 resident 安装
- 不改变 resident 的淘汰、队列和脏状态

### 3.2 write miss + temp hit

固定语义：

1. 命中活着的 `temp`
2. 直接从 `temp` 读出完整块视图
3. 再按正常 resident 插入路径安装到 `resident`
4. 然后应用 patch

也就是说：

- `write miss + temp hit` 会 materialize 到 `resident`
- 但这个动作的权威来源不是 remote，而是 `temp`

因此，`read miss` 和 `write miss` 命中 `temp` 的唯一区别应该固定收成：

- 读：不安装 resident
- 写：安装 resident 后再 patch

## 4. temp 不碰 resident 真状态

这版继续保持当前原则：

- `temp` 生命周期不回写 resident 真状态

也就是说：

- 远端 ACK 只作用于 `temp`
- `temp` 死亡不等于 resident 必须变化
- resident 是否存在、是否 dirty、是否要淘汰，继续走 resident 自己的规则

这条边界很重要，因为它把两件事分开了：

- `temp` 只负责一份 snapshot 的生死
- resident 只负责当前前台块状态

这样就不会把“旧 temp 的发送完成”和“新 resident 的当前状态”混成一件事。

## 5. temp 生命周期

这版建议把单份 `temp` 的生命周期明确成 3 段：

### 5.1 Alive

含义：

- 这份 `temp` 仍是当前权威副本

行为：

- 新来的 `resident miss` 允许从它取数
- worker 可以继续基于它做 flush
- 可以存在多个并发 reader

### 5.2 DeadPendingDelete

含义：

- 远端已经确认这份 `temp` 对应的数据发送成功
- 权威已经切到 remote
- 但物理删除还没完成
- 这份 `temp` 已经退休，不再占用 `temp slot`

行为：

- 新来的 miss 不再允许命中这份 `temp`
- 已经在它死亡前拿到 reader 资格的请求，允许继续读完
- 只有旧 reader 全部退出后，才允许物理删除
- 后续新的 dirty eviction / resident flush 可以立即复用刚释放出来的 `temp slot`

### 5.3 Deleted

含义：

- 这份 `temp` 已不再参与任何路径

行为：

- 不再可读
- 不再可 flush
- 可从状态表和 backend 中移除

## 6. temp slot 口径

这版建议把 `temp_slots` 的含义直接收紧为：

- 当前仍然具备权威身份、仍参与前台 `temp hit` 判定或后台发送/重试的 `temp` 元素上限

也就是说，`temp_slots` 约束的是：

- `Alive` temp 数

而不约束：

- 已经进入 `DeadPendingDelete`、只剩 reader 退场和物理删除收尾的 retired temp

例如：

1. 配置 `temp_slots = 64`
2. 当前有 `64` 个 `Alive` temp
3. 其中 `1` 个收到远端确认，切到 `DeadPendingDelete`
4. 那么从 slot 预算视角，这一刻的 authoritative temp 数立即变成 `63`
5. 此时新的 dirty eviction / resident flush 可以立刻使用这个释放出来的 slot

这条规则的目的，是避免：

- 已经得到远端确认、只差删除收尾的 temp
- 继续错误占着写回推进预算

否则前台 miss 和后台 flush 会被“已退休但未删除”的尾巴白白阻塞。

## 7. 计数建议

既然 `DeadPendingDelete` 不再占 slot，就需要把“权威 temp 数”和“退休 temp 数”拆开看。

建议至少区分 3 类计数：

### 7.1 authoritative temp count

含义：

- 当前 `Alive` 的 temp 数

用途：

- 这是 `temp_slots` 真正约束的对象
- 它决定还能不能接受新的 dirty eviction / resident snapshot

### 7.2 temp in-flight count

含义：

- 当前正在执行的 temp 相关操作数

包括但不限于：

- `temp.read`
- `temp.write`
- worker flush

这类计数是否继续完全受 `temp_slots` 约束，可以按执行模型再定。

但这版至少建议：

- `DeadPendingDelete` 之后的纯删除收尾，不再算回写推进 slot
- `temp.delete` 不再参与 `temp_slots` 准入竞争

### 7.3 retired temp count

含义：

- 当前处于 `DeadPendingDelete`、等待 reader token 清空并物理删除的 temp 数

用途：

- 它不占 `temp_slots`
- 但仍然占后台真实资源
- 需要单独观测，避免 reader token 泄漏时 retired temp 长期堆积

## 8. 死亡窗口

这版直接接受下面这条语义：

- `temp` 死亡前进入的读，正常走 `temp`
- `temp` 死亡后进入的读，直接 miss，转 remote

这意味着“死亡窗口”的解决方法不是加复杂回滚，而是：

- 把权威切换点定义清楚
- 把删除时机延后

所以这里真正需要原子化的是：

- 某次 miss 判定时，这份 `temp` 到底是 `Alive` 还是已经 `DeadPendingDelete`

这一步必须在统一状态锁下完成。

## 9. reader token

为了让 `DeadPendingDelete` 可安全存在，这版建议正式引入 `temp reader token` 概念。

### 9.1 作用

token 只表达一件事：

- 当前有一个前台请求已经合法进入这份 `temp` 的读路径

### 9.2 意义

只要还有 reader token：

- 这份 `temp` 就不能被物理删除

即使它已经：

- 远端 ACK 完成
- 进入 `DeadPendingDelete`

也仍然要等已有 reader 退出。

这正是 `DeadPendingDelete` 可以“立即释放 slot，但暂时还不能删文件/删内存块”的原因。

### 9.3 生命周期

token 的正确用法应是：

1. 锁内判定 `temp` 仍是 `Alive`
2. 锁内登记 token
3. 锁外做 `temp.read`
4. 读到前台私有 buffer 后
5. 回锁释放 token

关键点：

- token 只保护“正在从 temp 读”
- 不保护读完之后的 resident 安装、等待 resident slot、后续 patch

也就是说，当前台已经把字节读到私有 buffer 后，就应该和 `temp` 生命周期脱钩。

## 10. write miss temp hit 的单飞安装

`write miss + temp hit` 比 `read miss + temp hit` 多一个风险：

- 同块多个并发写可能同时都从 `temp` 读
- 然后同时尝试安装到 resident

因此这版建议在 cache 外层状态里增加一类单飞占位，例如：

- `temp_installing_to_resident[block_index]`

它只表达：

- 这个块当前已经有一个前台路径，正在把 temp 视图安装回 resident

后续同块写 miss 遇到它时：

- 不应再启动第二次 temp-install
- 而应等待已有安装完成，再按 resident hit / loading / 普通 miss 重新判定

这条占位应当属于 cache 外层协调状态，不混进 resident 真状态。

## 11. 异步点和锁规则

这版最重要的工程约束不是状态命名，而是异步点约束。

固定规则建议写死：

1. `temp.read`
2. `temp.write`
3. `temp.delete`
4. `right.read`
5. `right.write`

这 5 类 IO 必须全部锁外执行。

锁内只做：

- `plan`
- `reserve`
- `finalize`
- `notify`

进一步说：

- 任何等待都不能发生在“持锁 + 持有另一路 IO 资源 reservation”的状态下

否则很容易出现：

- 前台拿着 temp token 等 resident slot
- worker 等 token 清空删 temp
- 另一路又在等 worker 释放状态

即使不构成严格死锁，也会把等待图搞得很脏。

## 12. 一条推荐主链

### 12.1 read miss + temp hit

推荐流程：

1. 锁内判定：`resident miss && temp Alive`
2. 锁内登记 `temp reader token`
3. 解锁
4. 执行 `temp.read`
5. 回锁
6. 释放 token
7. 直接返回本次结果

### 12.2 write miss + temp hit

推荐流程：

1. 锁内判定：`resident miss && temp Alive`
2. 锁内登记 `temp reader token`
3. 若同块已有 `temp_installing_to_resident`，则不再重复启动，转等待
4. 解锁
5. 执行 `temp.read`
6. 回锁
7. 释放 token
8. 用前台私有 buffer 走正常 resident 插入 / 淘汰 / patch 流程

关键点：

- 第 8 步即使后续需要等 resident slot，也不应继续占着 `temp reader token`
- 因为数据此时已经进前台私有 buffer，后续和 temp 生命周期应当解耦

## 13. 对当前结构的影响

这版不会把 `temp` 重新抬成 resident 的平级缓存层。

它只是在现有 miss 路径里新增一个数据源分支：

- remote
- temp

但两者服务的后续行为不同：

- remote miss 仍走现有加载逻辑
- temp miss 命中时，读路径只临时取数，写路径才会安装 resident

所以这里的结构变化应该理解成：

- 补的是 `miss-after-resident` 的数据源选择
- 不是重构 resident / temp 的职责边界

## 14. 本稿结论

这版建议把 `temp` 收成下面这组固定语义：

1. `temp Alive` 期间，允许任意并发 miss 直接从 `temp` 取数
2. `read miss + temp hit` 只服务当前请求，不安装 resident
3. `write miss + temp hit` 从 `temp` 读完整块，再安装 resident 并 patch
4. 远端 ACK 后，`temp` 进入 `DeadPendingDelete`
5. `DeadPendingDelete` 一成立，就立即释放一个 `temp slot`
6. 死亡前已拿到 reader token 的请求继续完成
7. 死亡后新来的 miss 不再命中 `temp`，而是转 remote miss
8. 物理删除必须晚于 reader token 清空
9. 所有 temp/right IO 一律锁外执行
10. 写 miss temp hit 需要单独的 install-resident 单飞占位

如果这组规则成立，那么 `temp` 这一层就能同时解决：

- ACK 前后的短窗口一致性
- spilled dirty 再次被前台命中时的无谓远端补读
- 以及写 miss 在 `temp` 仍然活着时错误回远端读旧块的问题

## 15. 当前备注

本稿对应的问题当前已经按实现收口。

当前后续讨论应转到：

- `cold-chain` 顺序 miss 分流
- `cold write miss` 的 `read-before-write`
- partial sequential write 的整块累计覆盖
