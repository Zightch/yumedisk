# Cache

## 方向术语

本子项目按客户端视角使用“上行/下行”：

- 上行：客户端→服务端。
- 下行：服务端→客户端。

离开本目录的公共文档不再使用裸“上行/下行”，统一写明确的物理方向。

## 定位

`docs/projects/cache` 是当前 `NetworkMedia` 缓存设计的入口。

慢链路挂载方向的首轮实测见
[`docs/validation/cache-slow-link-direction-2026-11-25.md`](../../validation/cache-slow-link-direction-2026-11-25.md)；
可写盘的慢因是客户端→服务端写放大；只读盘默认旁路 cache，强制开启后则是 32 KiB
读块对分散元数据的过度读取。

正式矩阵计划见
[`docs/validation/cache-compression-recognition-matrix-2026-11-30.md`](../../validation/cache-compression-recognition-matrix-2026-11-30.md)。

当前版本默认只覆盖权威侧 `rw` 缓存，`ro` 继续直通；联调可用 `rust-cli` 的
`auth ... rocache=true` 强制只读盘走 cache 做对照，不改变产品默认行为。

![NetworkMedia 缓存结构](../../public/network-media/cache-structure.svg)

缓存仍然落在 `NetworkMedia` 内部，整体结构固定为：

```text
BackendRust <-> NetworkMedia <-> DiskSession
                    |
                    +-> 路径选择
                    +-> cache
```

其中 `rw` 路径里，`cache` 自身的内部主结构当前固定收成：

```text
BackendRust
   -> cache
      -> touched
      -> orchestration
      -> cache state
      -> resident / pre_write / temp
      -> execution / heavy_io_gate
      -> worker runtime
   -> DiskSession / AtIo
```

这版文档不再单独保留“行为模型”和“阻塞模型”两张总述页。

数据链、控制链、逻辑链、阻塞链，统一拆回各组件文档归属，避免总述页和代码实际范围继续分叉。

这里的总体范围先收紧为一组固定约定：

- `NetworkMedia` 的路径选择只负责复用和分流，不负责对齐、拼接、裁剪，也不负责 `60KiB` 协议拆片
- `cache` 左侧直接接 `BackendRust`，接受任意起始字节和任意长度
- `cache` 第一层先做触达块计算，把字节请求映射成当前配置块大小下的逻辑块列表
- `cache/orchestration` 负责 planning、前台重判、job 排队和 completion 状态迁移提交
- `cache/execution` 是唯一同步重 I/O 执行入口；`temp/right` I/O 一律从这里经过 `HeavyIoGate`
- `cache/state` 负责组合 resident、pre_write、temp lifecycle catalog、waiter 和 action 类型
- resident 只负责 `2Q`、dirty、pending patch、loading/ready 等本层状态
- `pre_write` 只承接 `resident miss + authoritative temp miss` 的冷写块，负责局部写覆盖合并和后续 handoff reservation
- `temp` 位于 resident 后侧，主要承接 snapshot / spill / flush；resident miss 命中活着的 `spilled_dirty` 时，也可以临时从 `temp` 取数
- `cache` 右侧面对 `DiskSession`，只产出按当前配置块大小对齐、固定块大小的 `read_at/write_at`
- `DiskSession` 继续作为远端 I/O 通道，并在内部吸收共享数据面的单次 `60KiB` 限制

## 文档目录

- [组件地图](./components.md)
- [使用模型](./usage-model.md)
- [触达层](./touched.md)
- [resident](./resident.md)
- [pre_write](./pre_write.md)
- [temp](./temp.md)
- [cache state](./state.md)
- [orchestration](./orchestration.md)
- [execution](./execution.md)
- [worker runtime](./worker.md)
- [运行约束](./runtime-constraints.md)
- [性能指标](./perf.md)

## 当前固定约定

- 只缓存 `rw`；`ro` 继续直通
- 块大小由 `CacheConfig.block_size_bytes` 配置；当前上层建议值可以设为 `32 KiB`
- `temp` 当前支持 `file` 和 `memory` 两种 backend
- resident 使用 `2Q = FIFO + LRU`
- `resident miss + authoritative temp miss` 的写不会立刻 remote read，而是先进入 `pre_write`
- `pre_write` 满整块后优先尝试 `pre_write -> temp`；temp 预算不足时继续由 `pre_write` 持有
- `read miss` 命中 `pre_write` 时，会先物化整块并安装 resident，再服务当前读
- dirty 数据离开 resident 前，必须先落 temp
- 单盘 temp 根目录建议为 `<system temp>/yumedisk-network-media/<server_address>/<remote_disk_id>/`
- 同一块同一时刻只允许一个 resident-temp flush snapshot
- `temp_slots` 当前只约束 `Alive temp` 数，以及会新建 `Alive temp` 的 pending slot claim 数
- `temp_io_parallelism` 当前只表达 send 并发，也就是 `Alive temp -> right.write_at` 的 worker 数
- `DeadPendingDelete` 和 delete 收尾不占 `temp_slots`；delete 也不占 `temp_io_parallelism`
- 前台现在只做裁决、排队、等待和重判，不再直接执行 `temp/right` 同步 I/O
- 执行层的同步重 I/O 统一受 `HeavyIoGate(global / temp_local / right)` 预算约束
- `pre_write_slots` 当前按元素个数控上限；`pre_write_ttl` 小于 `100ms` 会统一按 `100ms` 归一化
- clean eviction 直接丢弃，不进入 temp
- `spilled_dirty(Alive)` 再次被前台碰到时，允许直接从 `temp` 取数；`read miss` 不安装 resident，`write miss` 会从 `temp` 取完整块后安装 resident 再 patch
- miss 需要 dirty eviction 且 temp 已满时，前台请求必须阻塞
- `flush_and_wait()` 会强制推进 temp flush 和 `pre_write` drain；`Drop` 当前不保证全部脏数据刷空
- 后续性能回归见 [性能指标](./perf.md)
