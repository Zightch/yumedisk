# pre_write

## 定位

`pre_write` 位于 `cache/src/pre_write/`，是当前冷写 miss 的第一承接层。

它不是 resident 的附属脏位，而是 cache 主链中的 staging 层。

## 组件职责

`pre_write` 只承接下面这一类写：

- `resident miss + flush miss`

`pre_write` 负责：

- 保存同一逻辑块的局部写覆盖
- 维护 covered ranges
- 维护 `first_write_at`
- 维护生命周期和 reservation
- 在满整块、TTL 到期或容量压力时把 covered ranges 提交 flush
- 在读物化时提供 snapshot

它不负责：

- 直接改 resident 内部状态
- 直接改 flush 内部状态
- 直接决定远端 flush 完成态
- 直接发 right I/O

## 生命周期

当前 `pre_write` 生命周期固定为：

- `OpenPartial`
- `FullPendingPromote`
- `ReservedForReadMaterialize`
- `ReservedForFlushSubmit`

提交原因固定为：

- `FullPromote`
- `ForegroundCapacityPressure`
- `WorkerExpired`

## 对外接口

| 接口 | 说明 |
| --- | --- |
| `PreWriteCatalog::merge_or_create(...)` | 合并局部写，或新建元素 |
| `lookup(block_index)` | 查询块当前是否在 `pre_write` |
| `reserve_read_materialize(block_index)` | 为前台读物化预留 reservation |
| `reserve_flush_submit(block_index, cause)` | 为提交 flush 预留 reservation |
| `finish_read_materialize(...)` | 读物化完成后移除元素 |
| `finish_flush_submit(...)` | 提交 flush 成功后移除元素 |
| `cancel_reservation(...)` | 提交 / 物化失败后回滚 reservation |
| `select_reclaim_candidates()` | 选择容量回收候选，按 `first_write_at` 最老优先 |
| `select_expired_candidates(now, ttl)` | 选择 worker 到龄提交候选 |

## 数据链

1. `resident miss + flush miss` 的写先落入 `pre_write`。
2. `pre_write` 以逻辑块为单位持有 staging buffer，并记录 covered ranges、`first_write_at`、`valid_len`、lifecycle 和 reservation。
3. 命中已有元素的后续写继续合并。
4. covered range 覆盖整块后，元素进入 `FullPendingPromote`。
5. 读命中 `pre_write` 时：
   - 完整块直接用 snapshot 数据物化
   - 不完整块先 remote read 整块，再叠加覆盖
   - 物化后安装 resident，并移除元素
6. 满整块、TTL 到期或容量压力时：
   - 取 covered ranges 和对应数据
   - 直接调用 `flush.submit(offset, data)`，不读整块、不写整块
   - 成功后移除元素；提交阻塞时保留元素，读仍可从 `pre_write` 取数

## 控制链

1. 写 miss 先查 resident。
2. resident miss 后再查 flush 覆盖。
3. flush miss 后进入 `pre_write`。
4. 若命中已有元素且无 reservation，直接 merge patch。
5. 若命中已有 reservation，同块读写等待 reservation 完成。
6. merge 后补满整块：前台发起 `pre_write -> flush` 提交。
7. `pre_write` 已满且需要新建元素：先挑最老元素提交 flush，再重试当前写。
8. worker scan tick 或强制 flush 时，挑选到龄元素提交 flush。
9. `pre_write -> resident` 和 `pre_write -> flush` 的 handoff 统一由 orchestration transitions 提交。

固定细节：

- `first_write_at` 是 TTL 和“最老元素”判定基准。
- 后续同块 merge 不会重置 `first_write_at`。

## 逻辑链

- 它是冷写 miss 的第一落点。
- 它的目标是把“第一笔 partial write 就 remote read 整块”的成本延后。
- 它也参与读 miss 的特殊物化分支。
- 它和 flush 的职责不同：
  - `pre_write` 负责局部覆盖合并
  - flush 负责范围排队、合并和远端写

满整块判定：

- `covered_ranges` 只剩一个区间
- 且正好覆盖 `0..block_size`

worker 到龄提交的挑选规则：

- 先处理已满整块且未被 reservation 占用的元素
- 再处理超过 `pre_write_ttl` 的 partial 元素
- 强制 flush 时 partial 元素门槛压到 `0`

## 阻塞链

- 同块进入 reservation 后，后续同块读写等待 `PreWriteReservationInProgress`。
- 命中已有元素的 merge 写不受 `pre_write_slots` 满额影响。
- 只有需要新建元素时才受 `pre_write_slots` 背压。
- `pre_write` 满时，前台先提交最老元素，再重试当前写。
- 提交与 flush inflight 重叠时，前台等待 ack；元素保留期间读仍从 `pre_write` 取。
- 读命中 `pre_write` 需要物化时，继续遵守 resident admission 规则。

## 职责范围

- 只维护 staging buffer、覆盖范围、时间戳和 reservation。
- 不直接改 resident。
- 不直接改 flush 内部结构。
- 不直接写 right。

相关 handoff 和执行语义见：

- [flush.md](./flush.md)
- [orchestration.md](./orchestration.md)
- [worker.md](./worker.md)
