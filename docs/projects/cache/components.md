# 主要组件

## 总体结构

当前缓存层不是独立宿主，而是 `NetworkMedia` 内部的一个子系统：

```text
BackendRust
   <-> NetworkMedia
        ├─ mux -> DiskSession
        └─ cache
             ├─ 触达块计算
             ├─ orchestration
             ├─ execution
             ├─ cache state
             ├─ resident
             ├─ pre_write
             ├─ temp
             └─ runtime workers
```

这层的重点不是再造一套新的外部接口，而是在 `Media` 边界内把“字节语义”和“块语义”分开：

- `BackendRust` 继续按字节区间读写
- `DiskSession` 继续按远端 I/O 工作，并在内部吸收共享数据面的单次 `60KiB` 限制
- `cache` 负责把两边接起来，并把内部主线收成“触达块计算 -> orchestration -> execution -> state -> resident/pre_write/temp”

## `NetworkMedia`

`NetworkMedia` 仍然是对外的 `Media` 实现。

它的职责是：

- 持有当前网络盘的 session 和缓存状态
- 暴露 `read_locked()` 和 `write_locked()`
- 在 `ro` / `rw` 两种模式下走不同内部路径
- 统一处理 invalidation、停止和清理

它不再只是一个单纯透传层，但也不会把缓存状态扩散到 `BackendRust` 或 `network-core`。

## `mux`

`mux` 是一个很薄的复用器。

它只负责：

- 把请求分到 `ro` 直通路径或 `rw` 缓存路径
- 复用底层 `DiskSession`
- 在停止、失效、等待等场景下统一串联状态

它明确不负责：

- 按配置块大小的对齐
- 请求拼接和裁剪
- `60KiB` 协议拆片
- dirty 状态管理
- temp 文件管理

这些事情都属于 `cache`。

## `cache`

`cache` 是整个设计的核心。

它左侧面对 `BackendRust`，接受任意 offset 和任意长度；右侧面对 `DiskSession`，只产出按当前配置块大小对齐的固定块。

内部结构按顺序理解为：

1. 触达块计算
2. orchestration
3. job runtime / execution
4. cache state
5. resident / pre_write / temp
6. scheduler / executor / send workers

这里需要明确一点：

- `temp` 是 resident 后侧的 staging 层
- `pre_write` 是 resident 前侧的冷写 staging 层
- 它主要在 snapshot、spill、flush 时参与
- `pre_write` 只承接 `resident miss + authoritative temp miss` 的冷写块
- resident miss 命中活着的 `spilled_dirty` 时，也可以临时作为权威数据源
- 普通 resident read hit / write hit 不会经过 temp

它的职责包括：

- 任意字节请求到块请求的转换
- planning、前台重判、job 排队和 completion 提交
- remote/temp I/O completion 的状态迁移提交
- temp lifecycle catalog、pre_write catalog、waiter 和 action 类型管理
- resident block 管理
- `2Q` 队列维护
- dirty 标记和 snapshot 管理
- 冷写块覆盖合并、物化和到龄 drain
- temp 文件申请、复用和删除
- execution 预算控制和 worker 协同
- miss 阻塞和唤醒

这意味着缓存复杂性被收敛在一个地方，不会把块级规则散到其他层。

## 触达块计算

触达块计算是 `cache` 的最左侧入口。

它只做两件事：

- 把任意 `offset + len` 映射成有序的 touched block 列表
- 为每个逻辑块给出块内偏移、请求缓冲区偏移和本次有效长度

这一步只负责字节区间到逻辑块区间的翻译，不负责热点、dirty、temp 或 flush 决策。

## orchestration 与 state

当前 cache 相关实现按三处收口：

- `state/`
  - 承载 `CacheRuntimeState`
  - 拆出 `actions`
  - 拆出 `temp_catalog`
  - 拆出 `waiters`
- `pre_write/`
  - 承载 `PreWriteCatalog`
  - 拆出 `entry`
  - 拆出 `ranges`
- `orchestration/`
  - `planning` 只负责锁内动作选择和必要 reservation
  - `foreground` 只负责前台循环、排队、等待和重判
  - `jobs` 只负责 exec/send 队列
  - `worker` 只负责后台调度、job 执行和 completion 回交
  - `transitions` 负责跨 resident / pre_write / temp catalog / waiter 的状态迁移提交
- `execution.rs`
  - 是 `temp/right` 同步重 I/O 的唯一落点
  - 统一经过 `HeavyIoGate`

这层的边界是当前实现的结构闸口：底层 `resident`、`pre_write`、`temp backend` 和触达块计算都不反向持有 cache 业务状态；跨层迁移统一回到 orchestration 的 transition 口。

## resident 表和 `2Q`

resident 是当前仍在内存中的块集合。

resident 上面只保留两条队列：

- `FIFO`
  - 新块第一次进入缓存时放这里
- `LRU`
  - FIFO 再命中后提升到这里

这个模型的目标很直接：

- 用 FIFO 吸收一次性块
- 用 LRU 保留重复命中的热点块

## dirty / pre_write / spilled / temp

`pre_write` 是当前冷写 miss 的第一落点。

它只负责三件事：

- 保存同一逻辑块的局部写覆盖
- 在满整块时优先提升到 authoritative temp
- 在前台读或 worker drain 时提供 snapshot / reservation

它不负责：

- 直接改 resident 内部状态
- 直接写 temp lifecycle catalog
- 自己决定远端 flush 完成态

当前 `pre_write` 生命周期固定为：

- `OpenPartial`
- `FullPendingPromote`
- `ReservedForReadMaterialize`
- `ReservedForTempDrain`

dirty 块分两类：

- resident dirty
  - 块还在内存里，数据和脏位都还在 resident
- spilled dirty
  - 块已经被淘汰出 resident，temp 文件成了唯一权威副本

temp 文件只承担两件事：

- resident dirty flush 时的 snapshot 载体
- dirty eviction 后的临时权威副本

所以在结构上，temp 应该理解成 resident 后侧的 writeback staging，而不是 cache 的前台入口层。

这版实现里，resident 不再自己记录 temp 真状态，也不持有 `pre_write` 的局部覆盖状态。

- resident 只维护自己的 dirty/load/queue/pending patch
- `pre_write` 只维护自己的覆盖范围、staging buffer 和 reservation
- `resident_temp` 和 `spilled_dirty` 都收在 `cache/state/temp_catalog`
- temp 成功/失败都不再把状态回写进 resident
- `pre_write -> resident` / `pre_write -> temp` 的 handoff 统一由 `transitions` 提交

spilled dirty 再次被前台碰到时，当前正式语义是：

- `read miss + temp hit`
  - 直接从 temp 读
  - 只服务当前请求
  - 不安装 resident
- `write miss + temp hit`
  - 直接从 temp 取完整块
  - 安装到 resident
  - 再应用 patch
- 远端 ACK 后，对应 temp 会进入 `DeadPendingDelete`
  - 新请求不再命中它
  - 旧 reader 允许继续完成

这意味着 temp 当前仍是 writeback staging，但已经补成 resident miss 的特殊数据源分支。

它不是：

- WAL
- 崩溃恢复日志
- 长期持久化层

## runtime workers

当前后台运行时已经拆成三类固定角色：

- `scheduler worker`
  - 只做调度，不做 `temp/right` I/O
  - 优先选择 retired temp delete
  - 其次持续派发 `Alive temp -> right` send job
  - 最后在 scan tick 或强制 flush 时派发 `pre_write drain` / resident snapshot job
- `executor workers`
  - 只执行非 send job
  - 包括 snapshot temp write、`pre_write` 物化/排空、temp install、remote load、retired temp delete
- `send workers`
  - 只执行 `Alive temp -> right.write_at`
  - 数量直接取 `temp_io_parallelism`

当前实现口径是：

- 前台命中路径和 miss 裁决不会直接打 `temp/right` I/O
- 所有同步重 I/O 都统一经过 `execution` + `HeavyIoGate`
- `temp_io_parallelism` 只约束 send worker 并发，不再混入 snapshot / drain / delete
- `dirty_scan_interval` 只约束 scheduler 的扫描节拍，最小归一化到 `100ms`

它们不负责：

- 2Q 提升/降级
- 普通读命中
- 普通写命中
- 跨层直接改 resident / pre_write / temp catalog 真状态

## 后续性能回归

更细的性能回归口径见 [性能指标](./perf.md)。
