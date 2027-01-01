# 使用模型

## 总规则

`BackendRust` 继续只把 `NetworkMedia` 当作一个普通 `Media`。

`BackendRust` 只消费 ByteIO 四操作或 Page Section；`NetworkMedia` 是应用层 `Media`，向 Cache 提供下层 `byteio::ByteIo`：

- `read_at(offset, buffer)`
- `write_at(offset, data)`
- `fill_range(offset, length, value)`
- `flush()`

`Cache` 自身实现 `byteio::ByteIo`，缓存层不要求 `BackendRust` 改成块语义，也不要求 `DiskSession` 了解上层字节语义。

对 `rw` 路径，内部顺序固定理解为：

- 左侧由应用层 `Media` 作为 ByteIO 交给 `BackendRust`；缓存实例自身也是 ByteIO
- 先做 [touched](./touched.md)
- 再进 [orchestration](./orchestration.md) 做旁路 / resident / flush / remote 裁决
- 真正的同步重 I/O 大多下沉到 [execution](./execution.md) 和 [worker](./worker.md)；
  large read 旁路和多块缺失的 span 读是例外，在调用线程同步执行，但仍经过同一个
  执行入口
- resident、flush 分别落在对应组件文档

## `ro` 和 `rw`

- `ro`：默认继续直通，不创建缓存状态，不启动 worker；显式
  `allow_cache_on_read_only` 诊断/测试例外见 [运行约束](./runtime-constraints.md)。
- `rw`：进入缓存路径，使用 resident、flush 和背压规则。

这版设计只讨论 `rw` 缓存。

## 读路径

1. `BackendRust` 传入任意 offset 和长度。
2. `cache` 先做 [touched](./touched.md)，得出逻辑块列表。
3. 若长度达到 `large_read_bypass_bytes`，且没有 resident 脏块 / `LoadingRemote` /
   flush 覆盖，直接 `right.read_at`，不进入缓存。
4. 多块请求里至少两个块在 resident 和 flush 都缺失、且没有块处于 `LoadingRemote`
   时，先走 span 整段读：调用线程同步读一次远端，Ready 块直接 copy，flush 覆盖块用
   overlay 生成视图且不安装 resident，其余缺失块 best-effort 安装；读取期间只对实际
   发生 flush 提交/确认/退回的块重新逐块裁决。
5. 不适用 span 时逐块按 [resident](./resident.md) -> [flush](./flush.md) -> 远端 裁决。
6. resident ready 直接 copy；resident loading 等待。
7. flush 命中时在锁内 overlay pending/inflight，缺口合并成一次远端读；
   返回块视图但不安装 resident。
8. 都没有时才向 `DiskSession` 读远端块并安装 resident。
9. 连续读触发 readahead，并按 `block → 4×block → configured` 爬坡（默认
   `4 KiB → 16 KiB → 32 KiB`，上限 `64 KiB`：第一次只取当前块，第二次 `4×block`，
   第三次起用满 `configured`），把后续完整块机会性插入 resident；span 路径不触发
   readahead。

固定规则：

- readahead 只在单块缺失的远端读路径触发；span 路径不推进预取爬坡。
- large read 旁路不插入 resident、不触发 readahead、不改变容量。
- large read 与左侧脏数据重叠时整笔回 cache 路径，保证读到最新数据。
- 单块远端读由前台 enqueue job 并等待 reply；span 和 large read 旁路在调用线程同步
  执行远端读。

## 写路径

1. `BackendRust` 传入任意 offset 和长度。
2. `cache` 先做 [touched](./touched.md)。
3. 若长度达到 `large_write_bypass_bytes`，且不覆盖 resident：
   直接提交 [flush](./flush.md)，不产生块状态。等待容量后如果覆盖范围里出现了
   resident 块（例如读线程刚把它装入），放弃旁路并改走逐块路径。
4. 命中 [resident](./resident.md) 时直接 patch。
5. resident `LoadingRemote` 时等待 `WaitReason::RemoteLoad`，不挂 patch。
6. resident miss 时不读远端、不做 RMW：本次写的实际字节范围直接提交 [flush](./flush.md)，
   与同块已有的 pending 合并。整块写走 `Immediate`，局部写走 `Hold { flush_merge_ttl }`。
7. 提交前等 inflight 重叠解除和容量；等待会释放 state 锁，唤醒后复查同一块：
   已 Ready 就回到 patch，仍在加载就继续等，仍缺失才提交 flush。
8. flush pending 超过字节上限时提交阻塞，scheduler 先发最老范围。
9. 写入成功后，数据停留在 resident dirty 或 flush pending/inflight。
10. 远端发送由 [worker runtime](./worker.md) 推进。

固定规则：

- 远端写只有一个出口：flush send worker。
- partial write 仍然可以对外暴露，但交给远端的写可以是不对齐范围。
- large write 与 resident 重叠时回普通 cache 路径，避免留下旧 clean 页。
- large write 与 flush pending/inflight 重叠时由 flush 合并或阻塞。

## 后续性能回归

见 [性能指标](./perf.md)。

## 与 `BackendRust` 的配合

- 读路径里，`BackendRust` 先读 `Media`，再叠加自己的 staging overlay。
- 写路径里，AppKernel 的写碎片仍然先留在 `BackendRust staging`。
- `cache` 实际看到的是 staging commit 之后的 `write_at()`。
- `Cache::flush` 先排空本层脏块，再调用下层 `flush`；网络会话没有持久化屏障时返回 `UNSUPPORTED`，Cache 不会把它改成成功。

## 写成功的语义

`write_at()` 成功只表示：

- 本地缓存已经接受这次写

它不表示远端已经确认。flush 负责最终写回远端。
