# resident

## 定位

`resident` 位于 `cache/src/resident/`，是 cache 当前仍保留在内存中的整块集合。

它是前台普通读写命中的主承载层，但不是 temp 或 `pre_write` 的真状态来源。

## 组件职责

当前 resident 只负责：

- 持有内存中的整块数据
- 维护 `2Q = FIFO + LRU`
- 维护块的 `LoadState`
- 维护 `dirty_ranges`
- 维护 loading 期间的 `pending_patches`
- 为 orchestration 提供 insert / evict / promote / snapshot candidate 能力

它不负责：

- temp 生命周期
- `pre_write` 局部覆盖
- temp slot 预算
- temp/right I/O
- 跨层 handoff 完成态

## 组件状态

resident 当前的核心状态固定如下：

- `QueueRef`
  - `Fifo`
  - `Lru`
- `LoadState`
  - `LoadingRemote`
  - `Ready`
- `dirty_ranges`
  - ready resident 块上的脏区间
- `pending_patches`
  - loading resident 块上的待应用 patch
- `valid_len`
  - 该块真实有效字节数，允许尾块小于整块大小

resident 内部始终持有一整块大小的内存缓冲区，`valid_len` 只表达右侧真实有效数据范围。

## 对外接口

| 接口 | 说明 |
| --- | --- |
| `insert_ready(...)` | 插入 ready resident 块 |
| `begin_remote_load(...)` | 尝试开始一个 resident miss 的远端补块 |
| `insert_loading_placeholder(...)` | 预留 loading resident 块 |
| `finish_remote_load(...)` | 远端整块回来后完成装入 |
| `abort_remote_load(...)` | 远端补块失败后回滚 loading placeholder |
| `enqueue_pending_patch(...)` | 给 loading resident 块挂起 patch |
| `patch_ready_block(...)` | 给 ready resident 块直接打 patch |
| `record_hit(...)` | 记录 resident hit，并处理 FIFO/LRU 变化 |
| `select_insert_victim()` | 查询 FIFO admission victim |
| `select_promotion_victim()` | 查询 LRU promotion victim |
| `select_snapshot_candidate(...)` | 选择可做 resident dirty snapshot 的块 |
| `evict_block(...)` | 按块索引直接淘汰 resident 块 |
| `clear_dirty_ranges(...)` | 清掉已经成功 snapshot 的 dirty ranges |
| `mark_dirty_ranges(...)` | 把读物化得到的 resident 块重新标成 dirty |

## 数据链

当前 resident 的数据链固定如下：

1. miss 需要 resident 安装时，先插入 `LoadingRemote` placeholder
2. 远端整块返回后，`finish_remote_load()` 把整块数据写进 resident
3. 若 loading 期间已经有写命中同块，`pending_patches` 会在 load 完成时统一应用
4. resident hit 读直接从 resident copy
5. resident hit 写直接在 resident 内存上 patch，并记录 `dirty_ranges`
6. resident dirty snapshot 时，orchestration 会从 resident 拷一份整块数据出去，形成 temp reservation

这里要注意：

- resident 自己不写 temp
- resident 自己不提交 flush 完成态
- resident 只维护当前内存整块和本层 `2Q/load/dirty/pending patch`

## 控制链

当前 resident 的控制链固定如下：

1. orchestration 先判断 resident 是否命中
2. resident 命中时，直接 copy / patch，并尝试 `record_hit()`
3. resident miss 时，orchestration 先准备 admission slot
4. miss 若需要 dirty victim snapshot，真正的 snapshot temp write 仍由 orchestration + worker 接手
5. 远端 load / temp install / `pre_write` 物化完成后，再由 transitions 把完成态提交回 resident

也就是说，resident 负责本层块表和队列，真正的跨层 handoff 不在 resident 内部直接完成。

## 逻辑链

当前 resident 的逻辑规则固定如下：

- 新块首次进入 resident，一律先进 FIFO
- FIFO 块再次命中，尝试提升到 LRU
- LRU 块再次命中，只移动到 LRU 尾部
- clean victim 可以直接离开 resident
- dirty victim 离开 resident 前，必须先形成 temp 权威副本
- resident 命中的普通读写不会经过 temp
- loading resident 块不允许当成 ready 命中使用

`select_snapshot_candidate()` 当前只会选择：

- `LoadState::Ready`
- 有 `dirty_ranges`
- 没有 `pending_patches`
- 调用方判定允许 snapshot 的块

## 阻塞链

resident 自己不做等待，但 resident 相关阻塞会通过 orchestration 暴露成固定等待源：

- `RemoteLoadInProgress`
  - 同块 resident 仍在 `LoadingRemote`
- `VictimNotReady`
  - admission victim 还没 ready
- `VictimHasPendingPatches`
  - admission victim 还有 loading 期挂起 patch
- `VictimTempOpInProgress`
  - admission victim 当前仍有 temp 侧活动操作

另外还有一条 best-effort 规则：

- `FIFO -> LRU` 提升失败
  - 只表示队列退让
  - 当前 hit 仍然完成
  - 不构成前台阻塞

因此 resident 当前不会因为无关 miss 或后台 flush，把普通 resident hit 一起拖住。

## 边界

resident 的正式边界应保持如下：

- 不记录 temp 真状态
- 不吸收 `pre_write` 局部覆盖状态
- 不直接发 temp/right I/O
- 不自己提交跨层完成态

和 resident 配套的 temp / `pre_write` / orchestration 语义，分别见：

- [temp.md](./temp.md)
- [pre_write.md](./pre_write.md)
- [orchestration.md](./orchestration.md)
