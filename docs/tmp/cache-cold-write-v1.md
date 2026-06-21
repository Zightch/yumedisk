# cache cold write v1 草案

## 1. 背景

当前 `cache` 已经把 `temp v3` 的一致性窗口收住：

- `spilled_dirty(Alive)` 命中时
  - `read miss` 直接从 `temp` 取数，不装 `resident`
  - `write miss` 从 `temp` 取完整块，装 `resident` 后再 patch
- `DeadPendingDelete`
  - 新请求不再命中
  - 旧 reader 允许继续完成

当前剩余主问题集中在 `cold write miss`，尤其是顺序写。

现状基线仍然是：

- 非 `temp hit` 的 `write miss`
  - 先 remote read 整块
  - 再 patch

这会导致两个问题：

1. 顺序写首次命中某块时，哪怕很快就会被后续写补满整块，第一笔仍然已经发生 `read-before-write`
2. 单独加“冷写直接发远端”的旁路，会引入本地已接受写、但远端尚未完成期间的读写不一致窗口

## 2. 目标

本草案只解决一个主问题：

- 降低顺序 `cold write miss` 的 `read-before-write` 放大

同时保持下面两条不被打破：

- 写一旦被本地 cache 接受，前台读不能再直接看到旧远端块
- `cache` 右侧仍然只做整块 `read_at/write_at`

## 3. 非目标

这版不追求：

- 写返回即远端持久化
- 引入 WAL / 块版本号 / 崩溃恢复
- 把 `temp` 改成普通前台缓存层
- 为热点写重做当前 `resident` 主模型

## 4. 核心思路

在当前 `resident miss + write` 前面增加一层 `pre_write`，用来承接“还不值得立刻 remote read”的冷写块。

但这里要明确一个口径：

- `pre_write` 虽然叫前写层
- 逻辑上仍然在 touched-block 计算之后

原因很简单：

- 它本身就是按 `cache block size` 合并
- 不可能绕过逻辑块映射

所以正式主线应理解为：

```text
write request
  -> touched block 计算
  -> resident / temp / pre_write 裁决
  -> 必要时转 authoritative temp
  -> worker flush
```

### 4.1 目录与边界落点

`pre_write` 不继续塞进 `state/` 或 `orchestration/` 里零散长大，而是单独收成：

```text
cache/src/
  cache/
    orchestration/
    state/
  pre_write/
    mod.rs
    entry.rs
    catalog.rs
    ranges.rs
```

这里的边界直接定死：

- `pre_write/entry.rs`
  - 只定义单元素结构、生命周期、drain cause 和 reservation token
- `pre_write/catalog.rs`
  - 只持有 `HashMap<block_index, PreWriteEntry>`、元素计数、最老元素选择、到龄选择、reservation 提交
- `pre_write/ranges.rs`
  - 只负责覆盖区间 merge、整块判定、overlay 和 staging buffer 局部写辅助
- `pre_write/mod.rs`
  - 只暴露 `PreWriteCatalog`、`PreWriteEntrySnapshot`、`PreWriteLifecycle`、`PreWriteDrainCause`

它不直接做下面这些事：

- 不直接插入或淘汰 `resident`
- 不直接创建或退休 `temp`
- 不自己发起 remote read / temp write / remote write
- 不自己唤醒 waiter，也不自己决定 worker 调度

这些跨层动作统一由 `cache/orchestration` 编排，再通过 `transitions` 分别提交到：

- `resident`
- `pre_write`
- `temp catalog`
- `waiters`

## 5. 三层状态边界

本方案把本地权威块严格收成三层：

- `resident`
  - 热路径主承载层
  - 负责 `2Q`、dirty、pending patch
- `pre_write`
  - 只承接 `resident miss + authoritative temp miss` 的冷写块
  - 允许块尚未形成完整远端基底
- `authoritative temp`
  - 已经是完整块
  - 可直接参与当前 `temp v3` 的前台 miss 和后台 flush

固定不变量：

- 同一块任一时刻只能有一个本地权威来源
- 不允许同一块同时存在于：
  - `resident`
  - `pre_write`
  - `authoritative temp`

`DeadPendingDelete` 不再算权威来源。

## 6. `pre_write` 元素模型

`pre_write` 按逻辑块索引建元素。

例如：

- 第一笔写 `offset=0 len=16KiB`
- 第二笔写 `offset=16KiB len=16KiB`
- 在 `block_size=32KiB` 下
- 它们属于同一个 `pre_write` 元素

每个元素最少需要保存：

- `block_index`
- `block_size` 长度的 staging buffer
- 已覆盖区间集合
- `first_write_at`
- `last_update_at`
- 当前是否已经完整覆盖整块
- 当前是否正在：
  - 被前台读物化
  - 被周期清空
  - 被提升到 `temp`

这层的元素计数口径按“块个数”算，不按原始写请求条数算。

这里再额外定死一条：

- `first_write_at`
  - 只在元素首次创建时写入
  - 后续同块合并写不重置
  - `ttl` 和“最老元素”判定都只看它，不看 `last_update_at`

### 6.1 `pre_write` 生命周期

`pre_write` 元素只允许下面 4 个正式生命周期：

- `OpenPartial`
  - 还未覆盖满整块
  - 允许继续合并同块写
- `FullPendingPromote`
  - 已覆盖满整块
  - 优先等待直接提升到 `authoritative temp`
  - 仍允许继续合并同块写，但不再需要 remote base
- `ReservedForReadMaterialize`
  - 前台读已经拿到这块，准备形成完整块并装入 `resident`
  - 同块其它前台请求等待这一轮 handoff 完成后重判
- `ReservedForTempDrain`
  - worker、前台强制腾槽位或收尾路径已经拿到这块
  - 准备形成完整块并交给 `authoritative temp`

这里不再额外拆“正在 remote read”“正在写 temp”之类跨层生命周期；那些属于 orchestration 的锁外动作，不属于 `pre_write` 自己的真状态。

### 6.2 `pre_write` 安全 API

`pre_write` 对 orchestration 只暴露本层 API，不暴露跨层捷径。执行级口径先收成下面这组：

- `lookup(block_index)`
  - 查询是否存在元素，以及当前生命周期 / 是否满整块 / `first_write_at`
- `merge_or_create(block_index, valid_len, patch_range, patch_slice, now)`
  - 命中已有元素则直接合并
  - miss 时尝试新建
  - 只改 `pre_write` 自己
- `reserve_read_materialize(block_index)`
  - 为前台读拿到一份只读 snapshot，并把元素切到 `ReservedForReadMaterialize`
- `reserve_temp_drain(block_index, cause)`
  - 为满块提升、到龄 drain、前台腾槽位或收尾 drain 拿到 snapshot，并把元素切到 `ReservedForTempDrain`
- `select_oldest_reclaim_candidate()`
  - 只返回当前最老、且未被 reservation 占住的元素
- `select_expired_candidates(now)`
  - 只返回本轮到龄、且未被 reservation 占住的元素列表
- `finish_read_materialize(block_index, reservation_id)`
  - 只在 orchestration 已经把完整块装入 `resident` 后删除对应元素
- `finish_temp_drain(block_index, reservation_id)`
  - 只在 orchestration 已经把完整块交给 `authoritative temp` 后删除对应元素
- `cancel_reservation(block_index, reservation_id)`
  - 锁外 I/O 失败或 handoff 中止时把元素恢复到可继续参与裁决的状态

固定边界：

- `pre_write` 只返回 snapshot / reservation，不返回对 `resident` 或 `temp` 的可写引用
- `resident`、`pre_write`、`temp catalog` 各自只改自己的内部状态
- 跨层 handoff 统一由 `cache/orchestration/transitions` 串起来提交

## 7. 前台写路径

单块写入时，顺序固定为：

1. 先查 `resident`
2. 再查 `authoritative temp`
3. 都 miss 才进入 `pre_write`

具体语义如下。

### 7.1 `resident hit`

- 直接 patch `resident`
- 不进入 `pre_write`

### 7.2 `authoritative temp hit`

- 沿用当前 `temp v3`
- 从 `temp` 取完整块
- 装入 `resident`
- patch

### 7.3 `resident miss + temp miss`

- 直接写入 `pre_write`
- 不立刻 remote read
- 若命中已有 `pre_write` 元素
  - 直接合并覆盖
  - 不因为 `pre_write` 容量限制而阻塞

如果写入后该 `pre_write` 元素覆盖范围已满整块：

- 立刻尝试 `pre_write -> authoritative temp` 提升
- 这条路径不做 remote read
- 若 `temp` 当前不可准入
  - 本次前台写不等待
  - 该块继续由 `pre_write` 持有权威
  - 标记为“完整待提升”
  - 交给后续 worker 或前台强制排空路径继续推进

这里的关键约束是：

- 在 `temp` 真正接过权威之前
- 该块仍然由 `pre_write` 持有权威
- 不能出现“`pre_write` 已删，但 `temp` 还没建立”的空窗

### 7.4 `pre_write` 满

`pre_write` 容量按元素个数计算。

当新的 `resident miss + temp miss` 准备创建元素，但 `pre_write` 已满时：

- 选择 `first_write_at` 最老的元素强制排空
- 若该元素已经完整覆盖整块
  - 直接 `pre_write -> temp`
- 若该元素仍是不完整块
  - 执行 `read-before-write`
  - 再 `pre_write -> temp`
- 这条“为新元素腾槽位”的前台路径允许阻塞
- 只有旧元素正式交接给 `temp` 后，才能释放这个槽位

这里要刻意区分两类写：

- 命中已有 `pre_write` 元素的合并写
  - 不受 `pre_write` 满限制
- 需要新建 `pre_write` 元素的冷写
  - 会受 `pre_write` 满背压

### 7.5 `pre_write` 满时的前台强制腾槽位

这里再把前台阻塞口径收死：

- 只有“当前写需要新建 `pre_write` 元素，且 `pre_write` 已满”这一类请求会被 `pre_write` 背压
- 命中已有 `pre_write` 元素的合并写绝不因为 `pre_write` 满而阻塞
- 这条强制腾槽位路径由前台自己触发，但真正的跨层 handoff 仍然回到 orchestration

执行顺序固定为：

1. `pre_write.select_oldest_reclaim_candidate()`
2. `pre_write.reserve_temp_drain(..., cause=ForegroundCapacityPressure)`
3. 锁外形成完整块：
   - 满整块直接使用 snapshot
   - 不完整块先 remote read，再 overlay
4. 锁内通过 `transitions`：
   - 在 `temp catalog` 安装新 authoritative temp
   - 在 `pre_write` 完成 `finish_temp_drain`
5. 释放出一个 `pre_write` 槽位后，再创建当前新元素

这条路径允许阻塞当前冷写，但不允许在 `pre_write` 内部直接删元素或直接写 `temp` backend。

## 8. 前台读路径

读路径保持“先拿基底、再做覆盖”的口径。

单块读的顺序应理解为：

1. 先查 `resident`
2. 再查 `authoritative temp`
3. 再查 `pre_write`
4. 若命中 `pre_write`
   - 若该块已经完整覆盖整块
     - 直接从 `pre_write` 形成完整块视图
   - 若该块仍不完整
     - 先 remote read 整块
     - 再应用 `pre_write` 覆盖
   - 然后把整块放入 `resident`
   - 从 `pre_write` 删除该块
5. 三层都 miss 时，再走普通 remote read 装入 `resident`
6. 再从最终整块视图裁切本次请求字节返回给主机

这里的重点是：

- `pre_write` 只保存局部写覆盖
- 所以只要读碰到它，就要拿到一份完整块视图
- 完整块视图形成后，这块就不再适合继续留在 `pre_write`

因此这版固定规则为：

- 读一旦触发了 `pre_write` 覆盖
- 对应块必须转入 `resident`
- 对应 `pre_write` 元素必须删除

### 8.1 `pre_write` 命中后的 handoff 口径

这里的执行级边界也一起定死：

- 前台读命中 `pre_write` 时，不允许直接借 `pre_write` buffer 长期作为返回视图
- orchestration 必须先拿到 `pre_write.reserve_read_materialize(...)` 的 snapshot
- 锁外形成完整块：
  - 满整块：直接用 snapshot
  - 不完整块：remote read + overlay
- 锁内通过 `transitions`：
  - 把完整块装入 `resident`
  - 完成 `pre_write.finish_read_materialize(...)`
- 然后再从 `resident` 裁切本次返回字节

也就是说：

- `pre_write` 只负责把“本地已接收写但尚未物化成完整块”的事实保住
- 一旦读要求完整块视图，就必须把权威迁回 `resident`

## 9. 周期清空

这版不采用“等全局读写空闲后再清”的口径。

原因是：

- 持续顺序写下，系统可能长期不空闲
- `pre_write` 会无限堆积

因此正式建议是：

- worker 每 `100ms` 起一轮
- 每轮尽量处理全部“到龄”的 `pre_write` 元素
- 不要求全局空闲
- 若同块当前正被前台读写或正处于提升中，则跳过本轮

这里的“处理全部”要按下面口径理解：

- worker 不在某一个元素上原地等待
- 命中同块交接中、同块前台物化中这类局部阻塞
  - 跳过这个元素，继续看别的到龄元素
- 若推进过程中发现 `temp` 全局预算不可得
  - 直接结束本轮
  - 等下一个 tick 再继续

对单个到龄元素，处理规则如下。

### 9.1 已经完整覆盖整块

这类块原则上应该在前台写入时就尽快提升到 `authoritative temp`。

若周期扫到时仍未完成提升：

- 继续完成 `pre_write -> temp`
- 不走 remote read

### 9.2 仍是不完整块

这类块按“补完整块后转 temp”处理：

1. remote read 整块
2. 应用 `pre_write` 覆盖
3. 生成完整块 snapshot
4. 写入 `authoritative temp`
5. 删除 `pre_write`
6. 不安装 `resident`

这里故意不进 `resident`，目的是：

- 继续避免顺序冷链把 `resident` 污染成一次性块仓库

### 9.3 到龄 drain 的优先次序

worker 处理到龄 `pre_write` 时，应先处理两类块：

1. 已经完整覆盖整块、但之前因为 `temp` 不可准入而留下的“完整待提升”块
2. 其它超 `ttl` 的不完整块

这样可以保证：

- 已经不需要 `read-before-write` 的块先尽快离开 `pre_write`
- 顺序写形成的完整块不会反过来被不完整块的 `read-before-write` 拖慢

### 9.4 worker 与 orchestration 的协作边界

worker 这边也不允许直接操作 `pre_write` + `temp` + `resident` 三层内部细节，固定口径为：

- `planning`
  - 只在锁内选出：
    - 哪个 `Alive temp` 要 flush
    - 哪个 retired temp 要 delete
    - 哪些 `pre_write` 元素本轮要 drain
    - 哪个 resident dirty 要建 snapshot
- `worker`
  - 只执行锁外 I/O
  - 不在锁外持有共享状态引用
- `transitions`
  - 统一提交：
    - `pre_write -> temp`
    - `pre_write -> resident`
    - temp flush retire
    - delete 完成
    - resident dirty snapshot 完成

worker 处理 `pre_write` 时仍保持当前项目统一结构：

- 每次 tick 是一轮批量收束
- 本轮里尽量处理全部超 `ttl` 元素
- 但遇到局部 reservation 冲突就跳过该块
- 遇到 `temp` 全局预算不可得就结束本轮
- 不在某一个块上原地等待

## 10. 与 `resident` 的关系

理想不变量是：

- `pre_write` 和 `resident` 不重叠

但实现上仍要吸收竞态：

- 某块可能在 `pre_write` 清空过程中，被前台读先一步物化进 `resident`

因此 worker 侧要允许一个保底分支：

- 若准备清空某个 `pre_write` 元素时，发现该块已进入 `resident`
- 则直接把 `pre_write` 覆盖 patch 进 `resident`
- 然后删除 `pre_write`

这条分支主要用于吸收并发，不应该成为常态路径。

## 11. 与 `temp v3` 的关系

本方案不重新发明第二套发送链，而是明确复用当前 `temp v3`：

- `pre_write` 满整块
  - 直接转 `authoritative temp`
- `pre_write` 到龄但不完整
  - `remote read + overlay`
  - 再转 `authoritative temp`
- 进入 `authoritative temp` 后
  - 继续走现有：
    - `Alive`
    - `DeadPendingDelete`
    - reader token
    - flush / retry / delete

也就是说，`pre_write` 只解决“何时值得形成完整块”，不接管后续 `temp` 生命周期。

## 12. 为什么这版能改善顺序冷写

以 `block_size=32KiB` 为例：

- 第一笔写块前半 `16KiB`
- 第二笔很快写块后半 `16KiB`

当前实现里：

- 第一笔就已经 remote read 整块

本草案里：

- 第一笔先落 `pre_write`
- 第二笔合并进同一个块元素
- 合并满整块后直接转 `temp`
- 整个过程中不需要先读远端基底

因此它针对的不是“热点重写”，而正是当前最伤的“顺序冷写逐步补满块”。

## 13. 必须明确的额外约束

这版若继续推进，至少还要把下面几条一起定死：

### 13.1 `pre_write` 上限

这版直接收成“按元素个数限制”，不再再加一套总字节池。

原因是：

- `pre_write` 元素天然按整块 staging buffer 持有
- 块大小已经由 `block_size` 唯一决定
- 再叠一层总字节池会让前台背压条件变得含混

因此配置只新增：

- `pre_write_slots`
  - 表示最多允许多少个 `pre_write` 元素
  - `0` 非法
  - 建议默认值先收为 `64`
- `pre_write_ttl`
  - 表示元素从 `first_write_at` 起算的老化门槛
  - 小于 `100ms` 统一按 `100ms` 归一化
  - 建议默认值先收为 `200ms`

### 13.2 调度优先级

`pre_write` 的提升与清空，不能反向饿死现有 `temp` flush。

建议固定优先级为：

1. 先 flush 已存在 `authoritative temp`
2. 再 delete retired temp
3. 再处理到龄 `pre_write`
4. 最后才为 resident dirty 新建 snapshot

### 13.3 锁与异步点

必须继续保持：

- 锁内只做状态裁决
- remote read / temp write / remote write 都在锁外

避免把 `pre_write` 又做成新一层大锁。

### 13.4 收尾路径

当前 `cache` 已经有两条相关收尾入口：

- `flush_and_wait()`
  - 通过 `force_flush_requested` 触发强制推进
- `Drop / stop_requested`
  - 触发退出

`pre_write v1` 需要把“显式 flush / eject / 关闭前收尾”一起接入这条链，口径应是：

- 收尾时强制 drain 全部 `pre_write`
- 不再等 `ttl`
- 完整块直接 `pre_write -> temp`
- 不完整块仍要先形成完整块，再进 `temp`
- 这条路径不把结果装入 `resident`

这里要明确一条边界：

- 只因为用户准备退出，不代表不完整块可以直接绕过 `read-before-write`
- 在当前右侧仍然只接受整块写的前提下
- 若不先形成完整块，就会破坏未覆盖字节
- 所以“收尾路径可跳过前台可见性等待”，但不能跳过整块物化本身

这里还要再定一条和代码结构直接相关的规则：

- `flush_and_wait()`、`stop_requested`、`Drop` 不直接跨层扫 `pre_write` map
- 它们只通过 orchestration 发出“强制 drain 全部 pre_write”的控制信号
- 真正的元素遍历、reservation、I/O 和完成提交仍走 worker + transitions
- 这样收尾路径和正常周期路径共用同一条状态机，不再平行长出第二套特例代码

## 14. v1 推荐实现顺序

建议按下面顺序推进，而不是零散打补丁：

1. 先新建 `cache/src/pre_write/` 目录，落 `entry / catalog / ranges / mod`
2. 再把 `CacheRuntimeState` 扩成：
   - `resident`
   - `pre_write`
   - `temp catalog`
   - `waiters`
3. 再接前台 `write miss -> pre_write`
4. 再接前台 `read + pre_write overlay -> resident`
5. 再接 `pre_write -> temp` 的满块提升
6. 再接 `pre_write` 满时的最老元素强制排空
7. 再接 `100ms` 周期 drain 全部超 `ttl` 元素
8. 最后补 `flush_and_wait()` / `stop` / `Drop` 的 `pre_write` drain 统一收尾

## 15. 配置、观测与测试口径

### 15.1 配置新增

`CacheConfig` 这版新增两项：

- `pre_write_slots: usize`
  - 默认 `64`
  - 最小 `1`
  - `0` 直接视为非法配置
- `pre_write_ttl: Duration`
  - 默认 `200ms`
  - 最小归一化到 `100ms`

和现有配置的关系固定为：

- `block_size`
  - 决定每个 `pre_write` 元素 staging buffer 的大小
- `temp_slots`
  - 决定 `pre_write -> temp` 能否继续 handoff
- `dirty_scan_interval`
  - 继续决定 worker tick
  - 小于 `100ms` 同样统一按 `100ms` 归一化

### 15.2 最少观测项

这版要求最少补齐下面这些指标：

- `pre_write_live_peak`
- `pre_write_full_promote_hits`
- `pre_write_expired_drain_count`
- `pre_write_materialize_remote_reads`
- `pre_write_capacity_forced_drains`
- `pre_write_shutdown_drains`
- `pre_write_drain_failures`

`debug snapshot` 至少要能看见：

- 当前元素数
- 每个元素的 `block_index`
- lifecycle
- 是否满整块
- `first_write_at`
- 是否有 active reservation

### 15.3 最少测试座子

至少补下面这些确定性测试：

- 顺序两笔半块写补满整块，不发生第一次 `read-before-write`
- `pre_write` 不完整块命中前台读，发生一次 remote read + overlay，并转入 `resident`
- `pre_write` 满时，新元素冷写触发最老元素强制排空
- worker 一轮 drain 全部超 `ttl` 元素，而不是只做一个
- `temp` 满时，完整待提升块保持在 `pre_write`，前台后续同块写仍可继续合并
- `flush_and_wait()` / `Drop` 路径能够把全部 `pre_write` 排空
- 同块读/写/worker drain 冲突时，只阻塞同块，不全局冻结

## 16. 一句话结论

这版 `cold write v1` 的本质不是“整块特判快路”，而是：

- 为 `resident miss + write` 增加一个按块合并的冷写权威层
- 让顺序写有机会在本地先补满整块
- 只有在读触发、到龄清空或确实需要完整块时，才去拿远端基底
