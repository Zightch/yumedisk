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
可写盘的慢因是客户端→服务端写放大；只读盘默认旁路 cache，强制开启后则是读块对分散元数据的过度读取。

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
      -> orchestration（含 large read / large write 旁路判断）
      -> cache state
      -> resident / pre_write / flush
      -> execution / heavy_io_gate
      -> worker runtime
   -> DiskSession / AtIo
```

## 本轮七处变化

1. 块大小 `4 KiB`，FIFO/LRU/pre-write 容量按块数 ×8。
2. 连续读触发 32 KiB readahead（上限 64 KiB）。
3. large read 旁路：`length >= large_read_bypass_bytes` 且左侧无脏数据时直读远端。
4. large write 旁路：`length >= large_write_bypass_bytes` 且不覆盖 resident/pre-write 时直接提交 flush。
5. `temp` 层替换为 `flush` 层：dirty range 排队、inflight 重叠阻塞、推送前合并范围。
6. `flush` 只用内存，删除文件/内存介质选择和文件临时目录。
7. `pre_write` TTL 到期直接把 dirty ranges 提交 flush，不再整块拉取覆盖。

large I/O 阈值：

```text
large_read_bypass_bytes  = 64 * 1024
large_write_bypass_bytes = 64 * 1024
```

阈值可通过 `rust-cli` 的 `cc bigread=<bytes>` / `cc bigwrite=<bytes>` 调整；`0` 表示关闭。

## 总体范围

- `NetworkMedia` 的路径选择只负责复用和分流，不负责对齐、拼接、裁剪，也不负责 `64KiB` 协议拆片。
- `cache` 左侧直接接 `BackendRust`，接受任意起始字节和任意长度。
- `cache` 第一层先做触达块计算，把字节请求映射成当前配置块大小下的逻辑块列表。
- `cache/orchestration` 负责 planning、前台重判、job 排队和 completion 状态迁移提交。
- `cache/execution` 是唯一同步重 I/O 执行入口；所有远端 I/O 经过 `HeavyIoGate`。
- `cache/state` 负责组合 resident、pre_write、flush 和 action 类型。
- resident 只负责 `2Q`、dirty、pending patch、loading/ready 等本层状态。
- `pre_write` 只承接 `resident miss + flush miss` 的冷写块，负责局部写覆盖合并。
- `flush` 是唯一远端写出口：pending 范围排队、inflight 范围发送、重叠提交阻塞、写前合并。
- `cache` 右侧面对 `DiskSession`，可以提交任意 offset/length 的 `read_at/write_at`；
  `DiskSession` 内部吸收共享数据面单次 `64KiB` 限制。

## 文档目录

- [组件地图](./components.md)
- [使用模型](./usage-model.md)
- [触达层](./touched.md)
- [resident](./resident.md)
- [pre_write](./pre_write.md)
- [flush](./flush.md)
- [cache state](./state.md)
- [orchestration](./orchestration.md)
- [execution](./execution.md)
- [worker runtime](./worker.md)
- [运行约束](./runtime-constraints.md)
- [性能指标](./perf.md)

## 当前固定约定

- 只缓存 `rw`；`ro` 继续直通
- 块大小由 `CacheConfig.block_size_bytes` 配置，宿主默认 `4 KiB`
- resident 使用 `2Q = FIFO + LRU`
- `resident miss + flush miss` 的写不会立刻 remote read，而是先进入 `pre_write`
- `pre_write` 满整块或 TTL 到期后，把 covered ranges 直接提交 flush
- `flush` pending 保存在内存；远端写只由 send worker 发起
- 与 inflight 重叠的提交必须等待；pending 内后写覆盖先写
- 推送到远端前合并连续/重叠范围；单次写不超过传输层 `64 KiB`
- 读优先 resident、pre_write、flush pending/inflight，最后才读远端
- large read 与左侧脏数据重叠时回普通 cache 路径，避免读到远端旧值
- large write 与 resident/pre-write 重叠时回普通 cache 路径，避免留下旧 clean 页
- 单块同一时刻只有一个远端写请求；所有写序由 flush 层保证
- `flush_and_wait()` 会强制提交 resident dirty、pre_write 和 flush pending；
  `Drop` 当前不保证全部脏数据刷空
- 后续性能回归见 [性能指标](./perf.md)
