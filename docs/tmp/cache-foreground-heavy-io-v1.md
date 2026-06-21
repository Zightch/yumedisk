# cache foreground heavy io v1 草案

## 1. 背景

这轮定位下来，当前 `cache` 的明显卡顿问题，不是单纯 `tempio` 参数过大，而是结构上存在“前台线程直接执行重 I/O”的路径。

当前已确认的事实是：

- `network-core` 右侧 `read_at / write_at` 仍是同步 `send_request_and_wait()`
- `temp` 的 file backend 写入不是轻量覆盖，而是：
  - 写 `.temp.write`
  - `sync_all()`
  - rename/backup/rename
- `resident dirty eviction` 会在前台 miss 路径里直接做 `temp.write_block(...)`
- `pre_write` 进入后，又新增了前台：
  - remote read + overlay
  - `temp.write_block(...)`
  这两类重路径

所以当前真正的问题不是“worker 太多”本身，而是：

- 前台 miss 路径会亲自参与 `temp` 落盘
- 前台 miss 路径会亲自参与右侧同步远端 I/O
- worker 也在同时做同类 I/O
- 并发一高，前台线程、worker 线程、transport 写队列、文件落盘会一起进入拥塞

`tempio=4` 之所以明显缓解，只是把同时进入这条链的线程数压小了。它能止痛，但没有改掉根因。

## 2. 目标

这版草案只收一个主目标：

- 把 `cache` 中所有重 I/O 从前台路径移走，统一下沉到受控 worker

这里的“重 I/O”固定指：

- `temp.write_block`
- `temp.read_block`
- `temp.remove_block`
- `right.read_at`
- `right.write_at`

同时保持下面几条不被打破：

- `temp v3` 已收住的一致性语义不回退
- `pre_write` 仍然承接 `resident miss + authoritative temp miss` 的冷写块
- `resident hit` / `pre_write` 纯内存合并写不被新的后台结构拖慢
- touched / resident / pre_write / temp catalog 各层仍只维护自己的真状态

## 3. 非目标

这版不追求：

- 这轮直接把 `network-core` 改成真正异步协议栈
- 引入 WAL、崩溃恢复、版本号或远端写确认重放
- 把 `temp` backend 改成新格式
- 保留旧的“前台直接做 temp / remote I/O”兼容双轨

## 4. 当前根因结论

当前卡顿根因可以收成一句话：

- 同步远端 I/O + file temp 重落盘 + 前台直接执行重 I/O，在高并发下叠加成整机级拥塞

更具体地说，问题主要集中在下面几条链：

### 4.1 resident dirty eviction 前台 spill

当前 miss 若需要 resident 装入，而 victim 是 dirty：

- 前台会先同步把 victim snapshot 写进 `temp`
- 写完后才继续当前 miss

这条路径的问题不是语义错，而是：

- 当前 miss 线程自己承担了 `temp.write_block`
- `temp` 又是 file backend 的 `sync_all + rename`
- 一旦并发 miss 多，就会有很多前台线程同时卡在 temp 落盘

### 4.2 `pre_write` 前台 materialize / promote

`pre_write` 进入后，当前前台还会直接做：

- partial `pre_write` read 命中时：
  - `right.read_at`
  - overlay
  - 再装入 resident
- full / reclaim drain 时：
  - partial 块先 `right.read_at`
  - 再 `temp.write_block`

这让 `pre_write` 不只是“延后 `read-before-write`”，还把更多远端补读和 temp 落盘机会带到了前台线程里。

### 4.3 并发预算混在一起

当前 `tempio` 虽然已经从 `temp_slots` 里拆出来，但语义仍然偏粗：

- resident dirty snapshot temp write
- `pre_write -> temp`
- partial `pre_write` drain 的 remote read + temp write
- `temp flush -> right.write_at`

这些动作全都还挂在同一条重 I/O 并发口径附近。

它们消耗的资源其实不是一回事：

- 有的是本地 `temp` backend 压力
- 有的是右侧同步网络压力
- 有的是两者串联

## 5. 新主口径

这版结构重建后，前台和 worker 的职责应明确收成下面这句：

- 前台只裁决、预留、排队、等待、重判，不执行重 I/O
- worker 只执行重 I/O，不直接散装改多层状态

也就是：

### 5.1 前台只允许做的事

- touched block 计算
- resident hit copy / patch
- `pre_write` 内存合并
- temp / resident / pre_write / waiters 的状态预留
- 生成 I/O job
- 把 job 放进队列
- 等待同块或同预算状态变化
- 被唤醒后重判

### 5.2 前台明确不再做的事

- 不直接 `temp.write_block`
- 不直接 `temp.read_block`
- 不直接 `temp.remove_block`
- 不直接 `right.read_at`
- 不直接 `right.write_at`

### 5.3 worker 只负责的事

- 取出已预留 job
- 在锁外执行对应 I/O
- I/O 完成后回到 `transitions`
- 由 `transitions` 统一提交：
  - resident
  - pre_write
  - temp catalog
  - waiters

## 6. 需要下沉成 job 的动作

当前至少要把下面这些动作都收成统一 job，而不是继续散在前台分支里直接做：

- `SnapshotDirtyVictimToTemp`
  - resident dirty victim -> temp snapshot
- `FlushAliveTempToRight`
  - `spilled_dirty(Alive)` / `resident_temp(Alive)` -> right writeback
- `DeleteRetiredTemp`
  - `DeadPendingDelete` -> temp backend remove
- `MaterializePreWriteToResident`
  - partial `pre_write` 需要 remote read + overlay，再安装 resident
- `PromoteFullPreWriteToTemp`
  - full `pre_write` 直接写 `temp`
- `DrainPartialPreWriteToTemp`
  - partial `pre_write` 先 remote read + overlay，再写 `temp`

注意：

- `pre_write` 满整块后不再由前台同步 promote
- resident dirty eviction 也不再由前台同步 spill
- 前台强制腾 `pre_write` 槽位时，也只是排队并等待，不自己做 drain I/O

## 7. 并发预算拆分口径

这版不建议继续只保留一个 `tempio` 总预算。

至少应拆成两类：

- `temp_local_io_parallelism`
  - 约束 `temp.write / temp.read / temp.delete`
- `right_io_parallelism`
  - 约束 `right.read_at / right.write_at`

这样收的原因很直接：

- `temp` backend 是本地文件或内存资源
- `right` 是远端同步链路
- 两边拥塞面不同
- 一个预算只能做粗暴削峰，不能表达谁才是真瓶颈

如果后面还要继续细拆，再考虑：

- `right_read_parallelism`
- `right_write_parallelism`

但第一版不需要提前做这么细。

## 8. 前台行为如何变化

这版重构后，前台可见行为要收成下面几条：

### 8.1 resident dirty eviction

当前 miss 需要脏 victim 让位时：

1. 前台只做 victim snapshot reservation
2. 生成 `SnapshotDirtyVictimToTemp` job
3. 排队
4. 当前 miss 等待该 victim 状态变化
5. 完成后重判并继续

也就是：

- 允许前台等待
- 但不允许前台亲自 spill

### 8.2 `pre_write` read 命中

若 `pre_write` hit 需要形成完整块视图：

1. 前台只拿 reservation + snapshot
2. 生成 `MaterializePreWriteToResident` job
3. 排队
4. 当前读等待同块状态变化
5. 完成后重判，再从 resident 取数

### 8.3 `pre_write` full promote

若 `pre_write` 合并后已满整块：

- 不再由前台同步写 temp
- 前台只把它切到待 promote 状态并排队
- 当前写可以直接返回
- 后续读仍可从 `pre_write` 视图得到正确结果

这条很关键，因为它允许我们把重 I/O 彻底赶出前台，同时不打破“本地已接受写后不能读到旧值”的口径。

### 8.4 `pre_write` 满时的新建元素

这条仍允许阻塞，但阻塞语义要改成：

- 前台只触发“最老元素 drain job”
- 自己等待槽位释放
- 不亲自做 partial RMW / temp write

## 9. 结构边界建议

按开发原则第 5 条，这次不应该继续只在 `foreground.rs` 和 `worker.rs` 里堆更多分支。

建议把“重 I/O job”单独收成稳定子组件，例如：

```text
cache/src/cache/orchestration/
  planning.rs
  foreground.rs
  worker.rs
  transitions.rs
  jobs/
    mod.rs
    kinds.rs
    queue.rs
    budget.rs
```

其中边界先收成：

- `planning`
  - 只决定当前块要不要生成 job、生成什么 job、是否等待
- `foreground`
  - 只做循环、排队、等待、重判
- `jobs/queue`
  - 只持有待执行 job 队列
- `jobs/budget`
  - 只持有 `temp_local_io_parallelism` / `right_io_parallelism`
- `worker`
  - 只负责取 job、执行锁外 I/O、回交 completion
- `transitions`
  - 只负责 completion 提交，不直接发 I/O

## 10. 为什么这版能对准当前卡顿

这版不是“调小并发”，而是把高并发下最危险的事结构性收掉：

- 不再让前台线程直接卡在同步远端 I/O
- 不再让前台线程直接卡在 file temp `sync_all()`
- 同时进入重 I/O 的线程数改由 worker 预算硬限制
- `resident hit` / 纯 `pre_write` 合并写会和后侧重 I/O 更清楚地解耦

所以它解决的是根因：

- 不是把 `64` 改成 `4`
- 而是让“前台路径不再因为后侧高并发重 I/O 而把整机一起拖住”

## 11. 与当前正式口径的关系

这版只是讨论草案，还没有进入正式文档。

它与当前正式口径并不冲突，但会推动后续几个点改写：

- `behavior-model`
  - 不能再写成“前台自己执行某些 materialize / promote I/O”
- `blocking-model`
  - 要更明确区分“前台等待 job 完成”和“前台自己做 I/O”
- `runtime-constraints`
  - 要新增 job 队列、预算拆分、completion 回交边界
- `cache SDK`
  - 要补新的并发配置口径

## 12. 下一步建议

如果这版草案方向成立，下一步不建议直接继续改 `pre_write` 细节，而是先做一轮“重 I/O 下沉”重构：

1. 先不改最终行为语义，只改执行边界
2. 先把 resident dirty eviction spill 从前台挪走
3. 再把 `pre_write` materialize / promote / partial drain 挪走
4. 最后再拆并发预算和补测试

这样能避免：

- 一边继续叠功能
- 一边保留前台重 I/O
- 最后让 `pre_write` 和 orchestration 一起处于半新半旧状态

这版草案的核心判断只有一句：

- 当前 cache 的首要结构修复目标，不是再讨论更多冷写策略，而是先把前台重 I/O 清出去。
