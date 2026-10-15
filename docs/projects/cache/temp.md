# temp

## 定位

temp 位于 resident 后侧，是当前 cache 的 writeback staging / spill 层。

它主要承接：

- resident dirty snapshot
- dirty eviction spill
- `pre_write -> temp`
- `Alive temp -> right.write_at` flush
- `DeadPendingDelete` 的物理删除收尾

它不是：

- 普通读命中的前置缓存层
- WAL
- 崩溃恢复日志
- 长期持久化层

## 组件拆分

当前 temp 相关实现固定拆成两层：

- `cache/src/temp/`
  - backend 层
  - 只负责 `write_block / read_block / remove_block`
- `cache/src/cache/state/temp_catalog.rs`
  - lifecycle / reader / install / active op 层
  - 负责 `spilled_dirty`、`resident_temp`、`active_temp_ops`、`temp_installing_to_resident`

也就是说：

- backend 只做原始 temp I/O
- catalog 才持有 temp 业务语义

## 组件状态

当前 temp 相关状态固定如下：

- `TempLifecycle`
  - `Alive`
  - `DeadPendingDelete`
- `SpilledDirty`
  - resident 已经没有
  - temp 是唯一权威副本
- `ResidentTemp`
  - resident 里块还在
  - 但 cache 外层已经有这块的 temp snapshot
- `TempOpKind`
  - `SnapshotWrite`
  - `Flush`
  - `Delete`
- `temp_installing_to_resident`
  - 标记当前正从 temp 安装回 resident 的块
- `reader_count`
  - 保护已经进入 temp 读路径的前台请求

## 对外接口

backend 层接口：

| 接口 | 说明 |
| --- | --- |
| `TempStore::write_block(block_index, data)` | 写整块 temp |
| `TempStore::read_block(block_index, buffer)` | 读整块 temp |
| `TempStore::remove_block(block_index)` | 删除 temp |
| `TempStore::path_for_block(block_index)` | 计算 `file` backend 下的文件路径 |

catalog / state 层接口由 `CacheRuntimeState` 暴露，主要包括：

- `reserve_snapshot_temp_write()`
- `reserve_temp_flush()`
- `reserve_temp_delete()`
- `finish_temp_op()`
- `select_alive_temp_for_flush()`
- `select_retired_temp_for_delete()`
- `install_resident_temp()`
- `spill_resident_temp()`
- `finish_dirty_victim_snapshot()`
- `install_pre_write_temp()`
- `try_begin_spilled_dirty_reader()`
- `try_begin_spilled_dirty_install()`
- `finish_spilled_dirty_reader()`
- `finish_temp_install()`
- `move_spilled_dirty_to_resident_temp()`
- `retire_temp_after_flush_success()`
- `remove_retired_temp()`

## 数据链

当前 temp 的数据链固定如下：

1. resident dirty snapshot
   - resident 整块先拷贝到 temp reservation
   - snapshot temp write 成功后，块进入 `resident_temp(Alive)`
2. dirty victim spill
   - resident dirty victim 先形成 temp snapshot
   - resident 淘汰完成后，块进入 `spilled_dirty(Alive)`
3. `pre_write -> temp`
   - drain 成功后，权威从 `pre_write` 切到 `spilled_dirty(Alive)`
4. `Alive temp -> right.write_at`
   - send worker 从 temp 读整块，再写右侧
5. flush 成功
   - 对应 temp 进入 `DeadPendingDelete`
   - 同时立刻释放 `Alive temp` slot
6. delete
   - 只做物理收尾
   - 等旧 reader 清空后执行

另外当前前台还会用 temp 承接两条特殊 miss：

- `read miss + spilled_dirty(Alive) hit`
  - 直接从 temp 读
  - 只服务本次读
  - 不安装 resident
- `write miss + spilled_dirty(Alive) hit`
  - 从 temp 读完整块
  - 安装 resident
  - 再 patch

## 控制链

当前 temp 的控制链固定如下：

1. planning 先判断同块是否存在 `spilled_dirty(Alive)`
2. 若存在，则前台可走 temp read 或 temp install 分支
3. 若某块需要形成新 temp，必须先在 state/catalog 里做 reservation
4. 真正的 temp I/O 统一下沉到 execution / worker
5. worker 完成 temp I/O 后，统一通过 transitions 提交完成态
6. scheduler 只负责选择：
   - delete retired temp
   - send alive temp
   - scan tick / force flush 时再派发 producer 动作

当前 temp 的权威语义固定如下：

- `Alive`
  - 仍可被前台视为有效权威 temp
- `DeadPendingDelete`
  - 新请求不再命中
  - 旧 reader 允许继续完成
  - 物理删除延后到 reader 清空后

## 逻辑链

当前 temp 的逻辑角色固定如下：

- resident 后侧的 staging 层
- dirty 数据离开 resident 前的必要落点
- `spilled_dirty(Alive)` 命中时的临时权威数据源

temp backend 的目录约定固定为：

- `file` backend 文件名是 `block-<block_index>.temp`
- 建议根目录是 `<system temp>/yumedisk-network-media/<server_address>/<remote_disk_id>/`

当前 temp slot 语义固定如下：

- `temp_slots` 只看 `Alive temp` 和 pending new-live claim
- `DeadPendingDelete` 不再占 slot
- `Delete` 不占 slot
- `Flush` 不新增 slot

当前并发语义固定如下：

- `temp_io_parallelism` 只约束 send worker 数
- `SnapshotWrite` / `Flush` / `Delete` 由 `active_temp_ops` 做同块串行
- 前台 reader 通过 `reader_count` 保护自己不被提前 delete

## 阻塞链

当前 temp 相关阻塞固定如下：

- `SnapshotWriteInProgress`
  - 同块 temp snapshot 正在形成
  - 同块前台请求等待状态变化
- `TempInstallInProgress`
  - 同块正从 temp 安装回 resident
  - 同块写请求等待
- `DirtyEvictionSlotsFull`
  - 当前路径需要新 `Alive temp`
  - 但 `temp_slots` 预算不足
- worker flush 进行中
  - 只要 temp 仍是 `Alive`
  - 前台读 miss / 写 miss 仍可继续命中 temp

当前不构成新的前台阻塞的点：

- `DeadPendingDelete`
  - 已经释放 slot
  - 只是删除收尾未完成
- delete 本身
  - 不参与 `temp_io_parallelism`
  - 不是新的前台背压理由

## 职责范围

temp 的职责范围应保持如下：

- backend 只做 `write/read/delete`
- catalog 才持有 lifecycle 和 reader/install 语义
- temp 不直接改 resident
- temp 不直接改 `pre_write`
- temp/right I/O 完成态统一回到 transitions 提交

相关编排与执行语义见：

- [state.md](./state.md)
- [orchestration.md](./orchestration.md)
- [worker.md](./worker.md)
