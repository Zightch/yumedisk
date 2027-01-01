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

已执行的压缩/识别矩阵见
[`docs/validation/cache-compression-recognition-matrix-2026-11-30.md`](../../validation/cache-compression-recognition-matrix-2026-11-30.md)。

当前版本默认只覆盖权威侧 `rw` 缓存，`ro` 继续直通。只读 `rocache` 仅供开发者验证，
不是产品只读缓存；其开关说明、失效边界和 `tauri-client` 暴露范围统一见
[rust-cli network](../rust-cli/network.md)。

![NetworkMedia 缓存结构](../../public/network-media/cache-structure.svg)

缓存仍然落在 `NetworkMedia` 内部，整体结构固定为：

```text
BackendRust <-> NetworkMedia <-> DiskSession
                    |
                    +-> 路径选择（直通 DiskSession 或 Cache）
                    +-> cache（实现标准 ByteIO，消费 AlignedSession/DiskSession ByteIO）
```

其中 `rw` 路径里，`cache` 自身的内部主结构当前固定收成：

```text
BackendRust
   -> Media（ByteIo）-> NetworkMedia / Cache
      -> cache（Cache 自身实现 ByteIo）
         -> touched
         -> orchestration（含 large read / large write 旁路判断）
         -> cache state
         -> resident / flush
         -> execution / heavy_io_gate
         -> worker runtime
      -> DiskSession ByteIO
```

## 当前行为

1. 块大小、FIFO/LRU 容量等默认值统一见[运行约束](./runtime-constraints.md#默认值)，本文不重复数字。
2. 连续读 readahead 从 `block` 起爬坡：第一次连续读从 `block` 起，第二次 `4×block`，
   第三次到 `configured` 上限；任何一次不连续读都清零。默认值同样见
   [运行约束](./runtime-constraints.md#默认值)。
3. large read 旁路：`length >= large_read_bypass_bytes` 且左侧无脏数据时直读远端。
4. large write 旁路：`length >= large_write_bypass_bytes` 且不覆盖 resident 时直接提交 flush。

large I/O 阈值通过 `rust-cli` 的 `cc bigread=<bytes>` / `cc bigwrite=<bytes>` 调整；
`0` 表示关闭。默认值不在本文重复，唯一默认参数表见
[运行约束](./runtime-constraints.md#默认值)，`cc` 完整语法见
[rust-cli network](../rust-cli/network.md#runtime-命令面与缓存开关)。

## 总体范围

- `NetworkMedia` 的路径选择只负责复用和分流，不负责对齐、拼接、裁剪，也不负责 `64KiB` 协议拆片。
- `cache` 左侧通过 `NetworkMedia` 接入 `BackendRust`，接受任意起始字节和任意长度。
- `cache` 第一层先做触达块计算，把字节请求映射成当前配置块大小下的逻辑块列表。
- `cache/read`、`cache/write.rs` 和 `cache/wait.rs` 负责前台读写、等待和重新裁决。
- `cache/execution` 是唯一同步重 I/O 执行入口；所有远端 I/O 经过 `HeavyIoGate`。
- `cache/state` 负责组合 resident、flush、预取及生命周期状态。
- resident 只负责 `2Q`、dirty、loading/ready 等本层状态。
- `flush` 是唯一远端写回队列：承接 TTL 合并、字节容量、范围派发与 ack。
  组件内部细节见 [flush.md](./flush.md)。
- `cache` 右侧通过标准 `byteio::ByteIo` 消费 `DiskSession`（或 `NetworkMedia` 的内部 ByteIO 适配），可以提交任意 offset/length 的 `read_at/write_at`；
  `DiskSession` 内部吸收共享数据面单次 `64KiB` 限制。
- `Cache` 自身实现 `byteio::ByteIo`，`flush` 先排空本层脏块再调用下层 `flush`；下层 `UNSUPPORTED`/失败原样传播，写成功只表示本地缓存已接受。
- C 组件入口 `yumedisk_cache_*` 用整数 token 管理实例并只交付标准 ByteIO；停止后 ByteIO 返回 `INVALID_STATE`。

## 文档目录

- [组件地图](./components.md)
- [使用模型](./usage-model.md)
- [触达层](./touched.md)
- [resident](./resident.md)
- [flush](./flush.md)
- [cache state](./state.md)
- [orchestration](./orchestration.md)
- [execution](./execution.md)
- [worker runtime](./worker.md)
- [运行约束](./runtime-constraints.md)
- [性能指标](./perf.md)

## 当前固定约定

- 默认只缓存 `rw`；`ro` 继续直通，显式 `allow_cache_on_read_only` 开发者验证例外见
  [运行约束](./runtime-constraints.md)
- 块大小由 `CacheConfig.block_size_bytes` 配置，宿主默认值见[运行约束](./runtime-constraints.md#默认值)
- resident 使用 `2Q = FIFO + LRU`
- `resident miss` 的写不会立刻 remote read，而是把实际写的字节范围直接提交 `flush`
- 局部写走 `Hold { flush_merge_ttl }` 合并窗口；整块写和 large write 旁路走 `Immediate`
- `flush` pending 超过 `flush_pending_limit_bytes` 时提交阻塞，scheduler 先发最老范围
- `flush` pending 保存在内存；远端写只由 send worker 发起
- 与 inflight 重叠的提交必须等待；pending 内后写覆盖先写
- 推送到远端前合并连续/重叠范围；单次写可以超过 `64 KiB`，拆帧由传输层负责
- 读优先 resident、flush pending/inflight，最后才读远端
- large read 与左侧脏数据重叠时回普通 cache 路径，避免读到远端旧值
- large write 与 resident 重叠时回普通 cache 路径，避免留下旧 clean 页
- 同一字节范围同一时刻只有一个远端写请求；所有写序由 flush 层保证
- `flush_and_wait()` 会忽略合并窗口，强制提交 resident dirty 和 flush pending；
  `Drop` 当前不保证全部脏数据刷空（失败退避等细节见 [flush.md](./flush.md)）
- 后续性能回归见 [性能指标](./perf.md)
