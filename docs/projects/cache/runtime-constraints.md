# 运行约束

## 定位

本文只描述跨组件的全局运行约束。

组件自身的数据链、控制链、逻辑链、阻塞链，统一放回各组件文档：

- [resident.md](./resident.md)
- [pre_write.md](./pre_write.md)
- [temp.md](./temp.md)
- [state.md](./state.md)
- [orchestration.md](./orchestration.md)
- [execution.md](./execution.md)
- [worker.md](./worker.md)

## 宿主接口范围

当前 `cache` 的宿主接口范围固定如下：

- `ro` 路径不创建 cache 状态、不创建 temp、不启动 worker
- `rw` 路径才接入 cache
- `cache` 左侧继续接受任意 `offset + len`
- `cache` 右侧只允许按当前块大小对齐的整块 `read_at / write_at`
- `DiskSession` 内部继续吸收共享数据面单次 `64KiB` 限制

`cache` 组件本身不负责：

- 盘总大小语义
- 协议拆片
- `NetworkMedia` 路径选择之外的会话复用策略

## 配置与归一化

当前代码里，下列配置必须为正数：

- `block_size_bytes`
- `fifo_capacity_blocks`
- `lru_capacity_blocks`
- `temp_slots`
- `temp_io_parallelism`
- `pre_write_slots`

当前代码里，下列时间参数会统一做最小值归一化：

- `dirty_scan_interval < 100ms`
  - 统一按 `100ms` 收下
- `pre_write_ttl < 100ms`
  - 统一按 `100ms` 收下

块大小仍然由宿主决定，组件内部不写死固定数值。

## temp backend 与目录约束

当前支持两类 temp backend：

- `file`
- `memory`

建议单盘 temp 根目录固定为：

- `<system temp>/yumedisk-network-media/<server_address>/<remote_disk_id>/`

`file` backend 下，单块文件名固定为：

- `block-<block_index>.temp`

因此单块 temp 的建议落点形如：

- `<system temp>/yumedisk-network-media/<server_address>/<remote_disk_id>/block-<block_index>.temp`

当前不做：

- WAL
- 崩溃恢复 replay
- 重启后的脏数据恢复

因此启动时可以 best-effort 清理旧 temp。清理失败只记日志，不把挂载失败扩散出去。

## 资源计数语义

当前资源计数必须按下面约定理解：

- `temp_slots`
  - 只约束 `Alive temp` 数，以及会新建 `Alive temp` 的 pending slot claim
- `DeadPendingDelete`
  - 一成立就从 `Alive temp` 预算移出
- `Delete`
  - 不占 `temp_slots`
  - 也不占 `temp_io_parallelism`
- `temp_io_parallelism`
  - 只表示 send worker 数
  - 也就是 `Alive temp -> right.write_at` 的并发
- `pre_write_slots`
  - 按元素个数计
  - 命中已有元素的 merge 不受满额影响

当前组件不把 send 并发混成前台 temp 背压条件。

## 同步重 I/O 执行范围

当前同步重 I/O 的执行范围固定如下：

- 前台允许做：
  - touched 计算
  - resident 命中 copy / patch
  - `pre_write` 纯内存 merge
  - reservation / waiter / enqueue / retry
- 前台不直接决定 temp/right 生命周期
- 所有 temp/right 同步重 I/O 都必须经过 [execution](./execution.md) 的统一执行口
- 所有这类同步重 I/O 都统一受 `HeavyIoGate(global / temp_local / right)` 预算约束

当前 `HeavyIoGate` 的内部默认预算是：

- `global = 4`
- `temp_local = 4`
- `right = 4`

它和 `temp_io_parallelism` 是两套不同维度：

- `temp_io_parallelism` 控 send worker 数
- `HeavyIoGate` 控实际执行的重 I/O 许可

## flush / quiesce / stop 语义

当前生命周期语义固定如下：

- `wait_for_quiesce(timeout)`
  - 等待 resident、`pre_write`、temp 和 waiter 一起进入静稳
- `flush_and_wait(timeout)`
  - 设置 `force_flush_requested`
  - 唤醒 producer / send / job runtime
  - 把 `pre_write` 的到龄门槛压到 `0`
  - 等待全局进入静稳
- `Drop`
  - 只会设置 `stop_requested`
  - 唤醒所有等待者和 worker
  - 等 worker 退出并 `join`

当前 `Drop / stop` 不保证：

- resident dirty 全部刷空
- temp 全部 flush 完
- `pre_write` 全部 drain 完

## 诊断只读快照

`Cache::diagnostic_handle()` 提供一个弱引用、非阻塞的数字观测面，供宿主在独立诊断线程中读取。该 handle 不持有 cache 所有权，不会阻止 `Drop`，也不依赖 YDDR 或其他具体日志实现。

当前快照覆盖：

- cache 是否仍存活，以及主 state 是否能立即取得；
- dirty block、active temp operation、pre-write、live temp、flush in-flight 和前台 dirty-eviction waiter 数；
- force-flush 与 stop 状态；
- exec/send job 队列深度及各自最老 job 的排队时间；
- `HeavyIoGate` 的 global/temp-local/right 在途许可数。

计数语义固定为：

- `dirty_block_count` 按 `block_index` 去重，统计 resident 脏块、`Alive temp` 块和 `pre_write` 元素的并集。同一块同时存在多种脏态时只计 1。
- `active_temp_op_count` 只统计正在执行的 temp 操作数。它不产生新的脏数据，单独为真时不点亮 busy；`CacheActivitySnapshot::is_busy()` 只看 `dirty_block_count > 0`。

主 state、job queue 和 `HeavyIoGate` 只允许 `try_lock`。锁竞争时对应 `available` 字段为 false，其余已取得字段仍可返回；诊断不得等待 condvar、执行 temp/right I/O、扫描 payload 或改变 worker 唤醒。job 入队时间只用于计算年龄，不改变现有 FIFO 顺序和消费语义。

## 一致性语义

当前缓存模型依赖一个固定前提：

- 写端唯一

在这个前提下，语义固定如下：

- `write_locked()` 成功
  - 只表示本地 cache 已接受这次写
- resident dirty、`pre_write`、尚未完成 flush 的 `Alive temp`
  - 都不是 crash-safe
- 这版缓存的目标是“尽快同步”，不是“写返回即远端持久化”

因此接入方不能一边走 `Cache`，一边绕过 cache 直接改右侧介质，否则会破坏一致性。

## 后续性能回归

更细的性能回归方式见 [性能指标](./perf.md)。
