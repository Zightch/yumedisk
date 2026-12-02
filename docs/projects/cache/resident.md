# resident

## 定位

`resident` 位于 `cache/src/resident/`，是 cache 仍保留在内存中的整块集合。

它是前台普通读写命中的主承载层，但不是 flush 的状态来源。

## 组件职责

当前 resident 只负责：

- 持有内存中的整块数据
- 维护 `2Q = FIFO + LRU`
- 维护块的 `LoadState`
- 维护 `dirty_ranges`
- 为 orchestration 提供 insert / evict / promote / snapshot candidate 能力
- 为 readahead 提供机会性 `try_insert_ready`

它不负责：

- flush pending/inflight
- flush 预算
- right I/O
- 跨层 handoff 完成态

## 组件状态

- `QueueRef`
  - `Fifo`
  - `Lru`
- `LoadState`
  - `LoadingRemote`
  - `Ready`
- `dirty_ranges`
  - ready resident 块上的脏区间
- `valid_len`
  - 该块的有效字节数，允许尾块小于整块大小

resident 内部始终持有一整块大小的内存缓冲区，`valid_len` 只表达有效数据范围。

`pending_patches` / `PendingPatch` / `enqueue_pending_patch` / `VictimHasPendingPatches`
已从当前实现删除；历史设计记录见 `docs/progress/2026-05-31.md`，不代表当前行为。

## 对外接口

| 接口 | 说明 |
| --- | --- |
| `insert_loading_placeholder(...)` | 预留 loading resident 块 |
| `finish_remote_load(...)` | 远端整块数据回来后完成装入 |
| `abort_remote_load(...)` | 装载失败后回滚 loading placeholder |
| `patch_ready_block(...)` | 给 ready resident 块直接打 patch |
| `record_hit(...)` | 记录 resident hit，并处理 FIFO/LRU 变化 |
| `select_insert_victim()` | 查询 FIFO admission victim |
| `select_promotion_victim()` | 查询 LRU promotion victim |
| `select_snapshot_candidate(...)` | 选择可提交 flush 的 dirty 块 |
| `evict_block(...)` | 按块索引直接淘汰 resident 块 |
| `clear_dirty_ranges(...)` | 清掉已经成功提交 flush 的 dirty ranges |
| `try_insert_ready(...)` | readahead 在 FIFO 有空位时插入 clean 块 |

## 数据链

1. miss 需要 resident 安装时，先插入 `LoadingRemote` placeholder。
2. 远端整块数据返回后，`finish_remote_load()` 把整块写进 resident；flush 拼块只返回
   块视图，不安装 resident。
3. loading 期间的写在生产路径上直接等待 `RemoteLoadInProgress`，不挂 patch。
4. resident hit 读直接从 resident copy。
5. resident hit 写直接在内存上 patch，并记录 `dirty_ranges`。
6. dirty 提交 flush 时，orchestration 从 resident 拷出 dirty ranges，成功后清 dirty。

注意：

- resident 自己不提交 flush，也不决定远端写。
- resident 只维护当前内存整块和本层 `2Q/load/dirty`。

### loading 期间的写

块处于 `LoadingRemote` 时，写路径返回 `RemoteLoadInProgress` 并等待，不会在块上挂
patch。加载成功后写重新走正常裁决（Ready 后 patch）；加载失败时占位块被
`abort_remote_load` 撤销，等待者醒来后按最新 resident 状态重新裁决，不存在“挂起
patch 随失败块一起丢失”的额外状态。

## 控制链

1. orchestration 先判断 resident 是否命中。
2. 命中时直接 copy / patch，并尝试 `record_hit()`。
3. miss 时先准备 admission slot。
4. victim 是 dirty 时，前台先把 dirty ranges 提交 flush，再清 dirty、再淘汰。
5. 远端 load 完成后，由 transitions 提交回 resident；flush 拼块只返回块视图，不安装。

## 逻辑链

- 新块首次进入 resident，一律先进 FIFO。
- FIFO 块再次命中，尝试提升到 LRU。
- LRU 块再次命中，只移动到 LRU 尾部。
- clean victim 可以直接离开 resident。
- dirty victim 离开 resident 前，必须先把 dirty ranges 提交 flush。
- resident hit 的普通读写不会经过 flush。
- loading resident 块不允许当成 ready 命中使用。
- readahead 插入的块直接进 FIFO，不驱逐其他块；FIFO 满时放弃预取。

`select_snapshot_candidate()` 只选择：

- `LoadState::Ready`
- 有 `dirty_ranges`
- 调用方判定允许提交的块

## 阻塞链

resident 自己不做等待，但相关阻塞会通过 orchestration 暴露成固定等待源：

- `RemoteLoadInProgress`
- `VictimNotReady`

`FIFO -> LRU` 提升失败只表示队列退让，当前 hit 仍然完成，不构成前台阻塞。

## 职责范围

- 不记录 flush 状态
- 不直接发 right I/O
- 不自己提交跨层完成态

相关语义见：

- [flush.md](./flush.md)
- [orchestration.md](./orchestration.md)
