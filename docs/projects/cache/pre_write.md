# pre_write

## 定位

`pre_write` 位于 `cache/src/pre_write/`，是当前冷写 miss 的第一承接层。

它不是 resident 的附属脏位，也不是 temp 的前置真假态，而是 cache 主链中的正式 staging 层。

## 组件职责

当前 `pre_write` 只承接下面这一类写：

- `resident miss + authoritative temp miss`

这里的 authoritative temp 当前只指：

- `spilled_dirty(Alive)`

`pre_write` 当前负责：

- 保存同一逻辑块的局部写覆盖
- 维护 covered ranges
- 维护 `first_write_at` / `last_update_at`
- 维护生命周期和 reservation
- 在满整块时优先尝试 `pre_write -> temp`
- 在读物化、worker drain 或容量回收时提供 snapshot

它不负责：

- 直接改 resident 内部状态
- 直接改 temp catalog
- 直接决定远端 flush 完成态
- 直接发 temp/right I/O

## 生命周期

当前 `pre_write` 生命周期固定为：

- `OpenPartial`
- `FullPendingPromote`
- `ReservedForReadMaterialize`
- `ReservedForTempDrain`

当前 drain 原因固定为：

- `FullPromote`
- `ForegroundCapacityPressure`
- `WorkerExpired`

## 对外接口

| 接口 | 说明 |
| --- | --- |
| `PreWriteCatalog::merge_or_create(...)` | 合并局部写，或新建 `pre_write` 元素 |
| `lookup(block_index)` | 查询块当前是否在 `pre_write` |
| `reserve_read_materialize(block_index)` | 为前台读物化预留 reservation |
| `reserve_temp_drain(block_index, cause)` | 为 `pre_write -> temp` drain 预留 reservation |
| `finish_read_materialize(...)` | 读物化完成后移除元素 |
| `finish_temp_drain(...)` | drain 成功后移除元素 |
| `cancel_reservation(...)` | drain / materialize 失败后回滚 reservation |
| `select_reclaim_candidates()` | 选择容量回收候选，按 `first_write_at` 最老优先 |
| `select_expired_candidates(now, ttl)` | 选择 worker 到龄 drain 候选 |

## 数据链

当前 `pre_write` 的数据链固定如下：

1. `resident miss + authoritative temp miss` 的写先落入 `pre_write`
2. `pre_write` 以逻辑块为单位持有整块 staging buffer
3. 同时记录：
   - `covered_ranges`
   - `first_write_at`
   - `last_update_at`
   - `valid_len`
   - lifecycle
   - active reservation
4. 命中已有元素的后续写，会继续合并进同一个整块 staging buffer
5. 若 covered range 已覆盖整块，元素进入 `FullPendingPromote`
6. 当前读命中 `pre_write` 时：
   - 完整块直接用 snapshot 数据物化
   - 不完整块先 remote read 整块，再叠加覆盖
   - 物化后安装 resident，并移除 `pre_write`
7. 当前 worker drain `pre_write` 时：
   - 完整块直接写 temp
   - 不完整块先 remote read 整块，再叠加覆盖，最后写 temp

因此 `pre_write` 持有的是“整块视图里的局部有效内容”，不是已经落远端的权威块。

## 控制链

当前 `pre_write` 的控制链固定如下：

1. 写 miss 先查 resident
2. resident miss 后再查 `spilled_dirty(Alive)`
3. authoritative temp miss 后，才进入 `pre_write`
4. 若命中已有元素且无 reservation，直接 merge patch
5. 若命中已有 reservation，同块读写等待 reservation 完成
6. 若 merge 后补满整块，前台优先尝试直接发起 `pre_write -> temp`
7. 若 `pre_write` 已满且当前写需要新建元素，前台先挑最老元素发起容量回收 drain，再重试当前写
8. worker scan tick 或强制 flush 到来时，会挑选到龄元素做后台 drain
9. `pre_write -> resident` 和 `pre_write -> temp` 的真正 handoff，统一由 orchestration transitions 提交

这里要注意两个固定细节：

- `first_write_at` 是 TTL 和“最老元素”判定基准
- 后续同块 merge 不会重置 `first_write_at`

## 逻辑链

当前 `pre_write` 的逻辑角色固定如下：

- 它是冷写 miss 的第一落点
- 它的目标是把“第一笔 partial write 就 remote read 整块”的成本延后
- 它不仅是写路径结构，也参与读 miss 的特殊物化分支
- 它和 temp 的职责不同：
  - `pre_write` 负责局部覆盖合并和后续 handoff
  - temp 负责 authoritative staging / spill / flush

当前满整块判定规则固定为：

- `covered_ranges` 只剩一个区间
- 且这个区间正好覆盖 `0..block_size`

当前 worker 到龄 drain 的挑选规则固定为：

- 先处理已满整块且未被 reservation 占用的元素
- 再处理超过 `pre_write_ttl` 的 partial 元素
- 强制 flush 时，partial 元素的到龄门槛会压到 `0`

## 阻塞链

当前 `pre_write` 相关阻塞固定如下：

- 同块一旦进入 reservation
  - 后续同块读写都等待
  - 等待源为 `PreWriteReservationInProgress`
- 命中已有元素的 merge 写
  - 不因为 `pre_write_slots` 已满而阻塞
- 只有“当前写需要新建 `pre_write` 元素”时
  - 才会受 `pre_write_slots` 背压
- `pre_write` 已满时
  - 前台会先发起最老元素 drain
  - 若该 drain 也拿不到 temp 预算，当前写才真正等待
- 读命中 `pre_write`
  - 若当前块正被 reservation 占用，则先等待
  - 若允许物化，还要继续遵守 resident admission 规则
- 满整块但暂时拿不到 temp 预算
  - 不构成新的全局阻塞
  - 该块继续保留在 `pre_write`
  - 后续同块写仍可继续 merge

所以 `pre_write` 当前不是全局冻结点，而是三类局部约束：

- 同块 reservation 串行
- 新建元素受容量背压
- drain 受 temp 预算背压

## 边界

`pre_write` 的正式边界必须继续收紧：

- 只维护本层 staging buffer、覆盖范围、时间戳和 reservation
- 不直接改 resident
- 不直接改 temp catalog
- 不直接写 temp/right

相关的 handoff 和执行语义分别见：

- [temp.md](./temp.md)
- [orchestration.md](./orchestration.md)
- [worker.md](./worker.md)
