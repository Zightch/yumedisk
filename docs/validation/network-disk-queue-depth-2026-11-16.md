# 网络盘队列深度与单请求路径复核（2026-11-16）

针对 [`network-disk-performance-2026-11-15.md`](network-disk-performance-2026-11-15.md)
里“4K 随机 Q32T1 只比 Q1T1 高 9%、顺序 1M 被钉在 56 MB/s”的审查意见，复核这条路径
到底在哪一层被串行化，以及现有代码里还有哪些硬上限。

## 1. 结论

- **文档的 1.09× 比例无法复现**：同一份“整理后”客户端二进制在同一天的冷启动会话是
  2.3×、暖会话是 3.7×，“Q32 不 scale”更像那次会话的冷启动 / AIMD 状态，不是稳定上限。
- **真正的单请求路径瓶颈在客户端，不在服务端**：4K 请求的端到端延迟约 1.4 ms，而服务端
  在同样链路上能把这些请求做到 1.4 万 IOPS 以上。用真实 Rust 客户端测服务端时，QD1 →
  QD32 的读 IOPS 从 2.3 k 涨到 14.7 k，说明服务端不是 742 IOPS 的原因。
- 审查点到的三类结构上限确实存在，其中两类这次修掉了：
  1. 一笔大于 60 KiB 的 IO 被拆成多个 `MAX_DATA_PLANE_RAW_BYTES` 分片后**串行**发送，
     1 MiB 就是 18 个往返，顺序吞吐被钉在 `60 KiB / RTT`（实测约 56 MB/s）。**已修**。
  2. 服务端每个连接只有 **2 个**数据 worker，单连接同时在取数据的请求最多两个。**已修**。
  3. 客户端写路径只有**一个 commit 线程**，写并发天然是 1；AppKernel 的读 worker 也是
     在一批事件里逐个回调 `read_bytes`，并发上限是 worker 数（4）。**未改**，见第 5 节。

## 2. 复核方法与数据

### 2.1 服务端数据面并发（进程内探针）

`server/internal/sessionio` 里用一个阻塞 1 ms 的假 handler，按不同 offered depth 发
`OpReadAt` / `OpWriteAt`，记录同时在 handler 里的峰值：

| 版本 | 读峰值并发 | 读 QD1 | 读 QD8 | 读 QD32 | 写峰值并发 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 改前（2 worker） | 2 | 701 | 1381 | 1236 | 1 |
| 改后（8 worker） | 8 | 755 | 6095 | 5578 | 1 |

写仍然严格串行：`dispatchDataTask` 要求写等本 session 已准入的读排空，且同一时刻只允许
一个写在飞。这是数据面的顺序语义，本次没有放宽。

### 2.2 真实客户端 + 真实 storer（不经过 Windows 驱动）

`windows/network-core/examples/io_probe.rs` 直接打开会话，用 N 个线程发同一 session 的
读写。链路是宿主 → vm_debian（VMnet），storer 为 whole + 2 GB RAM 盘：

| 负载 | 改分片前 | 改分片后 |
| --- | ---: | ---: |
| 4K 读 QD1 | 2.3 k IOPS / 435 µs | 2.3 k IOPS / 435 µs |
| 4K 读 QD32 | 14.7 k IOPS / 2.2 ms | 14.7 k IOPS / 2.2 ms |
| 1M 读 QD1 | 90 MB/s | **161 MB/s** |
| 1M 读 QD8 | 219 MB/s | **697 MB/s** |

4K 不受影响（一笔 4K 就是一个分片），1M 的收益来自同时保持 8 个 60 KiB 分片在飞。
服务端 2 worker / 8 worker 在 4K QD32 和 1M QD1 上没有可分辨差异（17.7 k / 13.1 k 对
16.2 k / 16.9 k，1M QD1 159 / 115 对 121 / 114），说明这一段不是服务端窗口在卡。

### 2.3 Windows 栈（vm_win11，cache 关、压缩关，DiskSpd 同 11-15 参数）

同一台 vm_win11、同一个 storer、同一格式化参数，只换客户端二进制：

| 负载 | 整理后客户端（冷/暖） | 加分片流水后 |
| --- | ---: | ---: |
| 4K 读 Q1T1 | 299 / 316 IOPS | 695 / 718 IOPS |
| 4K 读 Q8T1 | 891 | 2 154 / 2 099 IOPS |
| 4K 读 Q32T1 | 687 / 1 181 IOPS | 2 660 / 2 652 IOPS |
| 1M 读 Q1T1 | — | 124 / 127 MB/s |
| 1M 读 Q8T1 | — | 319 / 283 MB/s |

4K 的数字跨会话波动很大（同一二进制冷 687、暖 1 181），因此 11-15 文档里的 742 不应
当成系统能力上限；4K 那一列新旧二进制的差异不能归因于分片流水（4K 不触发分片），只能
说明会话之间差别很大。可归因的收益在 1M：11-15 的 56–60 MB/s，现在是 124–127 MB/s
（QD1）和约 300 MB/s（QD8）。

## 3. 根因

1. **分片串行**：`DiskSession::read_at` / `write_at` 按 60 KiB 切完就逐片 `await`，
   一笔 1 MiB 请求 = 18 个 RTT。这是顺序吞吐上限的直接来源。
2. **服务端窗口 2**：`sessionio` 每连接固定两个数据 worker，客户端再多的 offered depth
   也进不来。它不是本次 742 IOPS 的原因（服务端还有 5 倍以上余量），但会限制更大的
   客户端窗口和多盘共用一条连接的场景。
3. **客户端写路径单线程**：`BackendRust` 只有一个 commit 线程按响应顺序把 staging 记录
   写进媒体，写并发 = 1；4K 随机写 QD1/QD32 基本一样（11-15 的 601 / 588 就是它）。
4. **AppKernel 批内串行**：读 worker 拿到一批事件后逐个调 `read_bytes`，单 worker 的并发
   是 1，整盘并发上限等于 read worker 数（默认 4）。AKPROBE 显示每 worker 的
   `avgbatch≈2.6`、`rt_avg≈3.9 ms`，即一个批里的读是一个接一个等网络返回的。

## 4. 本次修改

- `windows/network-core/src/disk_session/data_plane.rs`：大于一帧的读写按
  `CHUNK_PIPELINE_DEPTH = 8` 并发发分片，失败取第一条，未开始的分片不再发。分片互不
  重叠，语义不变；单分片请求仍走原来的直通路径。
- `server/internal/sessionio/runtime.go`：数据 worker 从固定 2 个改成可扩展的
  `dataWorkerCapacity = 8`，准入窗口从 8 提到 64；读之间完全并行，写仍然单飞并等待
  本 session 的读排空，顺序语义不变。
- 测试：`sessionio` 新增 `TestDataPlaneRunsReadsConcurrentlyAndWritesSerially`
  （断言读峰值并发 ≥ 4、写峰值并发 = 1）；`network-core` 的分片测试改成不依赖分片
  到达顺序（分片现在是并发发的）。

## 5. 还没修的部分

这两项都需要改数据面线程模型，且必须在装好驱动的 Windows 上验证，本轮没有动：

- **写并发**：把单 commit 线程换成“按 LBA 区间冲突调度的小提交池”。不同区间的提交可以
  并行，重叠区间仍然按原顺序；`commit_disk_runtime_staging` 现在把媒体实例从 runtime
  里 `take()` 出来并置 `media_copy_active` 挡住读，改并发前要先把这套租约/拷贝窗口
  改成支持多个提交，否则会出现“拿不到实例直接判提交失败”和读看到半写数据的问题。
- **AppKernel 批内并行**：在 `AkDiskHandleReadBatchCompletion` 里给一批事件加一个有界
  回调池，仍由 AppKernel 自己持有线程，`read_bytes` 文档本来就允许同盘并发调用。这会
  把读并发从“worker 数”抬到“worker 数 × 批内窗口”。
- **60 KiB 单帧上限**：分片流水已经让顺序吞吐不再等于 `60 KiB / RTT`，但单帧上限仍在；
  要再往上走得扩协议帧长或协商更大的数据面块，属于协议版本变更。

## 6. 复测建议

- 4K 的 QD 比例受会话冷启动和 AIMD 影响很大，报告里至少给“同一会话两轮”的数字，
  不要用挂载后第一轮代表稳态。
- 顺序 1M 用 QD1 和 QD8 两条曲线一起看：QD1 反映单请求流水，QD8 反映多流并发。
- 服务端窗口和客户端 commit 线程的差异要用 `io_probe`（不经 Windows 驱动）和
  AKPROBE（`read worker=…` / `commit jobs=…`）分开归因，避免把客户端上限算到服务端。
