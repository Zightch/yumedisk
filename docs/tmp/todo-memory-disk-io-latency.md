# 内存盘链路 I/O 延迟 TODO

本 TODO 定义从 Windows 存储栈到应用媒体的内存盘链路下一阶段优化。目标是让这条最直接的链路只受数据拷贝次数和往返次数限制，不再受轮询周期限制。文件盘和网络盘额外支付它们自身的延迟，不在本轮范围内。

当前实现和开发执行必须同时遵循：

- [`docs/development/development-principles.md`](../development/development-principles.md)
- [`docs/development/runtime-structure.md`](../development/runtime-structure.md)
- [`docs/development/workflow.md`](../development/workflow.md)
- [`docs/development/joint-debugging-environment.md`](../development/joint-debugging-environment.md)
- [`docs/protocols/driver-app/concurrency.md`](../protocols/driver-app/concurrency.md)
- [`docs/projects/rust-cli/README.md`](../projects/rust-cli/README.md)
- [`docs/progress/README.md`](../progress/README.md)

已完成部分见 [`docs/progress/2026-10-15.md`](../progress/2026-10-15.md) 的「内存盘链路读延迟修复（P0）」和 [`docs/progress/2026-10-16.md`](../progress/2026-10-16.md)。本节只列还没做的部分。

> 2026-10-20：稠密盘不再按容量回退批处理。超过 4 GiB 的盘改用分块 MDL 集合
> （每块 1 GiB，多个 MDL 锁同一视图），`Media::shared_memory_handle()` 仍是
> 可选能力，稀疏盘、文件盘、网络盘的路径不变。2 GiB 盘（两块）实测 4K Q1T1
> 读 62,606 / 写 57,527 IOPS、1M Q1T1 读 7,140 / 写 9,331 MiB/s，跨块读回
> 一致。tauri-client 与 rust-cli 在创建大于 1 GiB 的稠密盘时给出非阻塞提示。
> 细节见 [`docs/progress/2026-10-20.md`](../progress/2026-10-20.md)。

> 2026-10-19：4K 与 1M 的直通数据面已落地（共享 section + 锁定页，读写在
> `HwStartIo` 内完成）。denseMem 1 GiB / NTFS 4K / DiskSpd 单线程实测：
> 4K Q1T1 读 64,856、写 59,825 IOPS；4K Q32T1 读 61,848、写 58,205；
> 1M Q1T1 读 7,308、写 9,380 MiB/s；1M Q32T1 读 7,026、写 7,325 MiB/s。
> 4K Q1 已从 5.5k 提升约 11 倍；Q32 单线程仍受 StorPort 每 SRB 约 15 µs 的完成
> 成本限制（MemDiskSCSI 同样停在约 64k，4 线程可到 306k 读 / 211k 写）。
> 细节与产物见 [`docs/progress/2026-10-19.md`](../progress/2026-10-19.md) §11；
> 媒体接口边界（同一套 `Media`，直通是按句柄协商的可选能力，文件/网络盘仍走
> 批处理）见同文 §11.5。

> 2026-10-18：`AppKernel/src/disk/ak_disk.c`、`AppKernel/src/protocol/ak_protocol.c`、
> `YumeDiskKMDF/transport/transport.c` 已按开发原则第 5 条拆成组件目录（见
> [`docs/progress/2026-10-18.md`](../progress/2026-10-18.md)「按开发原则第 5 条拆分」）。
> 本文 §2、§3 里的旧文件名与行号是当时测量时的布局，用于对照原始探针输出；现行位置以
> 组件目录为准，规则类引用已更新。

## 1. 目标要求

- 内存盘在 `vm_win11` 的 DiskSpd 文件测试中，1M 顺序读、1M 顺序写、4K 随机读、4K 随机写四组在 Q1T1 和 Q8T1 下都随队列深度上升。
- 单请求平均延迟不再随队列深度线性增长到贴着 4 个 vCPU 的排队上限。ep2（直接控制端点，§2）启用后 4K 随机读 Q1T1 / Q32T1 为 8326.59 IOPS / 0.119 ms 和 22232.64～22733.14 IOPS / 0.131 ms，1M 顺序读 Q1T1 / Q8T1 为 2844.54～2956.40 / 6580.89～6783.44 MiB/s。Q32T1 的 22733 IOPS 已经越过「每笔 188 µs × 4 vCPU = 21277 IOPS」那条线，即每笔的成本必低于 176 µs；准确的边际 CPU 要重采样，见 §2.2。
- 写路径的拷贝次数继续下降。`commit_locked` 的整块克隆已经去掉，`stage_write_locked` 的 `to_vec()` 还留着。
- 应用停止响应时，读路径和写路径都能在有限时间内退出，不依赖额外的隐式事件。

## 2. 当前现状

2026-10-18 的现状与优化前基线 `56d18906`（2026-10-15 18:48，性能改造开始前的最后一个提交）的对照。两边都是当时的默认参数（`queue_depth=96` / `read_workers=12` / `write_workers=12`，与当时源码里的 `DEFAULT_*` 逐项相同；当前默认已改为 `4/4`），都在同一次开机内重建盘并 NTFS 4096 格式化 `X:`，DiskSpd 参数与 §7 一致；现状构建来自工作树（写 ack 直连端点，见 §2.4）`rust-cli-wackdirect.exe`，SHA-256 `7facade4…5561`。本轮第三方 ImDisk 内存盘 `Y:` 不在（`Get-Disk` 只有系统盘与 YumeDisk），窗口健康改由读组判断：4K Q1/Q8 读比 `fc9633f` 那轮快约 13%，1M 读持平，所以写组的倍数只会被低估。

| 用例 | 优化前 MiB/s | 优化前 IOPS | 现在 MiB/s | 现在 IOPS | 倍数 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 4K 随机读 Q1T1 | 0.24 | 61.97 | 27.11 | 6940.10 | 112.0× |
| 4K 随机读 Q8T1 | 2.30 | 588.60 | 92.18 | 23597.80 | 40.1× |
| 4K 随机写 Q1T1 | 8.08 | 2068.55 | 19.26 | 4931.59 | 2.38× |
| 4K 随机写 Q8T1 | 30.32 | 7762.36 | 55.93 | 14316.87 | 1.84× |
| 1M 顺序读 Q1T1 | 61.91 | 61.91 | 1468.51 | 1468.51 | 23.7× |
| 1M 顺序读 Q8T1 | 344.97 | 344.97 | 3434.05 | 3434.05 | 10.0× |
| 1M 顺序写 Q1T1 | 358.84 | 358.84 | 2724.61 | 2724.61 | 7.59× |
| 1M 顺序写 Q8T1 | 360.88 | 360.88 | 3963.67 | 3963.67 | 11.0× |

1M 的 IOPS 与 MiB/s 相同（1 MiB 块）；4K 的 MiB/s = IOPS × 4 / 1024。基线的两格读是 15.625 ms 时钟量子缺陷压出来的（§3 条目 1 的 P0），读的倍数里有一半来自那一条。`Y:` 上一轮的漂移系数（0.73–1.00）不能直接搬过来，本轮的窗口判据是上面那组读对照。原始输出与汇总见 `Z:\share\perf-20261018\`（`note-baseline56d18906-vs-head.txt`、`note-wackdirect.txt`），完整对照见 [`docs/progress/2026-10-18.md`](../progress/2026-10-18.md)。

depth=32 / workers=4 的同一构建：4K 随机读 Q1/Q8/Q32 为 3418.19 / 13971.76 / 42610.48 IOPS，4K 随机写 Q1/Q8 为 3191.05 / 14671.69 IOPS，1M 顺序读 Q1/Q8 为 2224.67 / 7935.66 MiB/s，1M 顺序写 Q1/Q8 为 2031.74 / 4021.80 MiB/s。该配置在基线时代没有对应数字，不与上表相减。

2026-10-16 的 base/ep2 两臂、ep2 的结构与 SRB 竞态见 [`docs/progress/2026-10-16.md`](../progress/2026-10-16.md)；§2.1、§2.2 保留当时的单笔成本分析，供 §3 各条目引用。

### 2.1 一笔 1 MiB 读的拷贝和往返

读槽的输出缓冲是一段连续区间，布局固定为 `[YUMEDISK_READ_SLOT_EVENT (32 字节)][载荷]`（`YUMEDISK_READ_ACK_SLOT_PAYLOAD_OFFSET` 为 32）。载荷区起步大小是 `read_split` 或扇区大小，应用在每批完成时按事件里的 `DataLength` 增长到装得下整笔（`AkDiskReadBatchEnsureStride`），所以一笔 1 MiB 读只有一个读槽事件和一块 1 MiB 的载荷区，事件与载荷在同一个 buffer 里。

拷贝两次：

| 拷贝 | 位置 | 执行线程 |
| --- | --- | --- |
| 媒体 → 槽缓冲的载荷区 | `windows/rust-cli/src/cli/local/memory/media.rs:35` 的 `copy_from_slice` | AppKernel 读 worker |
| 槽缓冲的载荷区 → `Srb->DataBuffer` | `windows/YumeDiskSCSI/YumeDiskSCSI/queue/read/read.c:408` 的 `RtlCopyMemory`（源地址由 KMDF 填进 `YUMEDISK_READ_ACK_SLOT.PayloadVa`） | 提交合并命令的线程：ep2 是 `rust-cli` 读 worker 自己（`transport/transport.c:150` 直接调 `SubmitRoutine`），base 是 KMDF slot worker 线程 |

往返一次应用↔内核穿越：合并命令 `YumeDiskCommandReadAckSlot` 同时交上一笔读的结算和该槽的下一次投递，它的完成就是下一笔读事件（`ak_disk.c` 的 `AkDiskIssueReadAckSlotAsync` 与 `AkDiskHandleReadSlotCompletion`）。稳态没有独立的投槽命令，也没有独立的 `READ_ACK`。

合并命令在 ep2 里走直接控制端点：KMDF 的 `ControlSubmitSlotMessage`（`transport/transport.c:150`）在提交者的栈上直接调小型端口的 `SubmitRoutine`，没有再经过 `IoQueueWorkItem` 和 `IoAllocateIrp`，所以结算一笔读的载荷拷贝和 SRB 完成跑在提交线程上（`rust-cli` 读 worker），不再交给 `System` 线程。代价是这次调用在小型端口把整条命令处理完之前不返回，实测 45.14 µs（见 2.2）。

配槽那一步不在这条调用里记账：槽登记完如果没有已经排队的读，命令以 `STATUS_PENDING` 返回，等读 SRB 到达时才在存储栈的线程上写读事件并完成这个挂起的控制请求。`CompletionTicks` 的均值（37.30 µs）只在提交者已经离开时才成立（`transport/transport.c:126`），按这个均值判，绝大多数配槽完成都发生在读 SRB 到达的线程上；要坐实需要一条来源计数器，见 §3 条目 1 第四步。

`windows/MemDiskSCSI` 在 `HwStartIo` 内只有一次 `RtlCopyMemory(数据源 → SRB)`，没有前一次拷贝，也没有应用↔内核穿越。这是两层差距可以先算出来的部分。

### 2.2 当前链路上的固定开销

`Y:` 那列取自 2026-10-16 更早一轮的同机对照，本轮没有重测 `Y:`，也没有重采 CPU；`X:` 那列是 ep2，延迟取 DiskSpd 的 `AvgLat`：

| 测试 | `X:`（denseMem，ep2） | `Y:`（内存盘） |
| --- | ---: | ---: |
| 4K 随机读 Q1T1 | 8326.59 IOPS / 0.119 ms | 40598.59 IOPS / 0.024 ms |
| 4K 随机读 Q8T1 | （未复测，base 臂 9571.84 / 0.820 ms） | 136883.14 IOPS / 0.024 ms |
| 4K 随机读 Q32T1 | 22232.64～22733.14 IOPS / 0.131 ms | 181231.96 IOPS / 0.022 ms |
| 1M 顺序读 Q1T1 | 2844.54～2956.40 MiB/s / 0.34 ms | 6744.00 MiB/s / 0.148 ms |
| 1M 顺序读 Q8T1 | 6580.89～6783.44 MiB/s / 1.09 ms | 7943.20 MiB/s / 1.002 ms |

同尺寸的差距现在是 4K 随机读 Q32T1 8.0 倍、4K Q1T1 4.9 倍、1M 顺序读 Q1T1 2.3 倍、1M Q8T1 1.17 倍。`Y:` 的每笔边际 CPU（4K 随机读 3.7 µs、1M 顺序读 100 µs，加 0.0945 µs/KiB）仍然可用，`X:` 的 188 µs/笔那一组数字来自合并命令那一轮，ep2 没有重采；Q32T1 的 22733 IOPS 已经把 188 µs/笔 那条线（4 vCPU 下 21277 IOPS）越过，所以现在每笔必低于 176 µs，准确值待重采。

**这张表是 1.1.4 的记录。** 1.2.0 的批量读（`READ_BATCH`）改写了读侧的固定成本：depth=32/workers=4 的 4K Q32T1 为 100627.72 IOPS / 0.195 ms，提交往返按批摊到 8.3 µs/笔、完成回投 3.0 µs/笔；但 Q1T1 与 1M 组出现回退，原因与后续改法见 §3 条目 1 第五步、第六步和 §4.3。两套数字不要混着比。

一笔读在链路上付的固定动作，按 ep2 的代码逐项：

| # | 动作 | 位置 | 计费线程 |
| --- | --- | --- | --- |
| 1 | 应用发合并命令：探针、544 字节 MDL、KMDF 分发，直接调小型端口 | `ak_disk.c` `AkDiskIssueReadAckSlotAsync` → `control/ioctl.c` `ControlHandleReadAckSlot` → `transport/transport.c:150` | 提交线程（`rust-cli` 读 worker） |
| 2 | 小型端口按 `EventId` 结算上一笔读：拷载荷进 `Srb->DataBuffer`、完成 SRB | `queue/queue.c:66` → `queue/read/read.c:361` `DiskApplyReadAck` | 提交线程 |
| 3 | 小型端口登记新槽并挂回队列，命令以 `STATUS_PENDING` 返回 | `queue/queue.c:95` `DiskRegisterReadSlot` | 提交线程 |
| 4 | 读 SRB 到达时配槽：回填 32 字节读事件、完成挂起的控制请求 | `queue/read/read.c:179` `DiskDrainReadSlots` | 存储栈线程（`System`） |
| 5 | KMDF 完成回调把控制请求交回应用 | `transport/transport.c:99` `ControlCompleteDirectSlot` → `WdfRequestCompleteWithInformation` | 存储栈线程（`System`） |

ep2 探针实测（覆盖 114.8 万笔读，4K 与 1M 混合；数字在 session 结束时随 `rm target=all` 打印）：

| 计数器 | 计时区间 | 均值 | 样本 |
| --- | --- | ---: | ---: |
| `CallDriverTicks` | `transport/transport.c:174-183`，包住一次 `SubmitRoutine` 调用 | 45.14 µs | 1149834 |
| `AckApplyTicks` | `queue/queue.c:83-104`，包住 `DiskApplyReadAck` + `DiskRegisterReadSlot`（含它调用的配槽） | 44.84 µs | 1148151 |
| `PairTicks` | `queue/read/read.c:214-233`，包住回填事件 + `DiskCompleteSlot` + `DiskFree` | 37.99 µs | 1148151 |
| `CompletionTicks` | `transport/transport.c:123-134`，包住 `WdfRequestCompleteWithInformation` 和会话引用释放 | 37.30 µs | 与 `PairTicks` 同次 |
| `SubmitQueueTicks` / `IrpPrepTicks` | 原 work item 与 `IoAllocateIrp` 的开销 | 0（那两处代码已删） | — |

读法与不能做的事：

- `AckApplyTicks` 的区间在代码里包住 `DiskRegisterReadSlot`，而 `PairTicks` 的计时点在被它调用的 `DiskDrainReadSlots` 里，两者是包含关系；`CallDriverTicks` 又是它们的外层。三个数不能相加，也不能相减出「结算一笔读」多少钱。
- `PairTicks` 的 37.99 µs 里绝大部分是 `CompletionTicks` 的 37.30 µs，即 KMDF 完成一次控制请求加释放会话引用；回填 32 字节事件和 `DiskFree` 合计不到 1 µs。
- `CompletionTicks` 只在提交者已经离开（`transport/transport.c:126` 的 `ownerState == 1`）时才会走 `WdfRequestCompleteWithInformation`。它 37.30 µs 的均值说明配槽完成绝大多数不是发生在合并命令的提交线程上，而是发生在读 SRB 到达的线程上，即动作 4、5 记在 `System`；要坐实这一点需要一条「配槽发生在哪条路径」的计数器，见 §3 条目 1 第四步。
- 探针没有把 `DiskApplyReadAck` 和 `DiskRegisterReadSlot` 拆开，所以「结算一笔读」和「登记一个槽」各自多少 µs 还没有直接数字；动作 1 那 45.14 µs 是两者的和。
- 应用侧（`ak_disk.c:2406-2662` 的 worker 探针）：12 个读 worker 各服务 ≈95670 笔，`issue_us≈6.35e6`、`drain_us≈3.5e6`，而 `wait_idle_us≈4.3～5.0e7` 加 `wait_event_us≈7.3～7.9e7` 占 `wall_us≈1.321e8` 的约 92%，投递加收割只占约 7%。`rt_avg_us`（22.5～31.6）不是单笔往返：`PostTick` 在投递返回之后才记（`ak_disk.c:1448`），这个数字量的是「读事件已经被驱动写好、应用下一轮才收割到」的存放时间，且只统计 < 50 ms 的样本。
- 每笔读仍各付一次完成回调（37.30 µs，`System`）和一次提交往返（45.14 µs，提交线程）。这两个数都按笔付，是下一步压成本的入口（§3 条目 1 第五步）。

还不能删的部分：

- `windows/BackendRust/src/staging.rs`：`stage_write_locked` 仍用 `data_buffer.to_vec()` 复制一份写槽数据。调用方 `AkDiskStageWriteSlot` 传进来的是 `header->Data`，指向每槽复用、下一次投槽前会 `memset` 的 `SlotBuffer`，Rust 侧必须持有自己的副本，所以这笔拷贝在当前缓冲复用关系下无法直接删除。
- `windows/BackendRust/src/runtime.rs`：`host_read_bytes` 取 `read()`，`host_stage_write` 和 `run_signal_loop` 的提交取 `write()`，三者共用 per-disk 的 `RwLock<DiskRuntime>`，媒体提交期间读请求会排队。`commit_disk_runtime_staging`（`runtime.rs:1743`）把 `media.instance` 取出来之后仍在这把写锁内调 `media.write_locked`。

### 2.3 2026-10-17 的同机对照（条目 3）

同一次开机、同一个 `rust-cli` 会话（合并命令 + ep2 + 条目 5 的 `1.1.3` 包），每个用例先 `X:` 后 `Y:`，`X:` 重建并 NTFS 4096 格式化，`Y:` 是同机的 TweakCube 内存盘：

| 用例 | `X:` IOPS / MiB/s / AvgLat | `Y:` IOPS / MiB/s / AvgLat | 倍率 |
| --- | --- | --- | ---: |
| 4K 随机读 Q1T1 | 7245.7 / 28.3 / 0.137 ms | 38535.0 / 150.5 / 0.026 ms | 5.3 |
| 4K 随机读 Q8T1 | 30613.3 / 119.6 / 0.107 ms | 124842.3 / 487.7 / 0.031 ms | 4.1 |
| 4K 随机读 Q32T1 | 30799.5 / 120.3 / 0.106 ms | 185395.3 / 724.2 / 0.024 ms | 6.0 |
| 4K 随机写 Q1T1 | 3169.1 / 12.4 / 0.314 ms | 25447.3 / 99.4 / 0.039 ms | 8.0 |
| 4K 随机写 Q8T1 | 12385.4 / 48.4 / 0.474 ms | 114563.2 / 447.5 / 0.032 ms | 9.2 |
| 4K 随机写 Q32T1 | 12817.6 / 50.1 / 0.495 ms | 151704.0 / 592.6 / 0.026 ms | 11.8 |
| 1M 顺序读 Q1T1 | 2632.4 / 2632.4 / 0.379 ms | 6058.8 / 6058.8 / 0.164 ms | 2.3 |
| 1M 顺序读 Q8T1 | 6558.7 / 6558.7 / 0.971 ms | 7222.6 / 7222.6 / 1.101 ms | 1.1 |
| 1M 顺序读 Q32T1 | 6427.0 / 6427.0 / 1.035 ms | 7584.8 / 7584.8 / 4.202 ms | 1.2 |
| 1M 顺序写 Q1T1 | 1386.6 / 1386.6 / 0.719 ms | 7261.3 / 7261.3 / 0.137 ms | 5.2 |
| 1M 顺序写 Q8T1 | 1892.2 / 1892.2 / 4.166 ms | 7972.9 / 7972.9 / 0.999 ms | 4.2 |
| 1M 顺序写 Q32T1 | 1944.2 / 1944.2 / 16.392 ms | 7401.5 / 7401.5 / 4.312 ms | 3.8 |

- 读在 Q8 就到平台（30613 → 30799 IOPS，延迟 0.107 → 0.106 ms），平台 = 32.5 µs/笔。应用侧 rust-cli 每笔约 42 µs CPU（Q32 占 0.96 核），不是线程上限；与 `Y:` 的差在每笔一次的提交 + 完成回投。
- 写完全不随深度上升：4K Q8 → Q32 为 12385 → 12818 IOPS（延迟 0.474 → 0.495 ms），1M Q8 → Q32 为 1892 → 1944 IOPS（延迟 4.166 → 16.392 ms）。延迟按深度线性涨而吞吐不动，说明写路径有一个单线程串行段，量级 78 µs/笔（4K）和 514 µs/笔（1M，约等于 1 MiB 以 2 GiB/s 单线程拷贝）。这是条目 2 的直接靶子。
- 1M 读与 `Y:` 只差 1.1～1.2 倍，但 rust-cli 每 MiB 花 668 µs（Q32 用掉 4.4 核）：这一段是应用侧两次拷贝的 CPU（§2.1），不是驱动往返。
- 矩阵之后同会话重测 4K Q32 读掉到 20973 IOPS / 0.139 ms，重建盘（`rm target=0` + `mem size=1024`）后恢复 31180 IOPS / 0.104 ms。同期 `AKPROBE path` 的 `call_driver_us` 从 13.00 涨到 27.53。这是相关性，不是归因：该字段是全会话累计均值，要条目 1 第四步的窗口化拆分才能定位。**（2026-10-17 补：拆分结果是结算 36～48 µs/笔、登记 0.6～0.79 µs/笔，见 §3 条目 1 第四步；同日另一次掉到 13～15k 属整机层面的窗口问题、与代码无关，见 §7。）**
- 四个完成校验计数全 0，今天 `disk` Event 11 为 0。条件、完整数字和原始数据见 [`docs/progress/2026-10-17.md`](../progress/2026-10-17.md) 与 `Z:\share\perf-20261017\check-item3.txt`。

### 2.4 2026-10-18 写 ack 直连控制端点（§3 条目 8）

写 ack 刷写线程原来每批都走 `ControlProxyMessage` → `ControlProxyCommand` → `ControlSendPreparedMiniportBuffer`（`ZwDeviceIoControlFile(IOCTL_SCSI_MINIPORT)` + `ZwWaitForSingleObject`）。探针在 4K Q8 / Q32 写上读到 `issue_us=158.33 / 158.65`、`avgranges=3.12 / 3.51`、`apply_us=37.77 / 41.21`：issue 是固定成本，14603 IOPS 时刷写线程约 91% 忙。改成和读一样的直接控制端点后：

| 计数器 | 代理路径 | 直连端点 |
| --- | ---: | ---: |
| `writeack issue_us` | 158.33 / 158.65 | 40.91 / 34.07 |
| `writeack avgranges` | 3.12 / 3.51 | 1.18 / 1.28 |
| `writeack apply_us` | 37.77 / 41.21 | 25.38 / 24.99 |
| `path ack_us` | 72.68 | 20.08 / 35.51 |

issue 变便宜后批从约 3.2 掉到约 1.2（刷写线程一被唤醒就把队列取空），单次 flush 的 CPU 从约 196 µs 降到 60–65 µs，刷写线程占用从约 91% 降到约 36%。同窗口 DiskSpd：4K Q1 写 11.89 → 19.26 MiB/s（+62%）、1M Q1 写 2026.55 → 2724.61（+34%）、1M Q8 写 3229.93 → 3963.67（+23%），4K Q8 写持平。**4K Q8/Q32 的写吞吐不再由 ack 刷写线程限制，下一层是上游 SRB 提交/完成与写 worker 排队。** 构建身份、完整表与原始数据见 [`docs/progress/2026-10-18.md`](../progress/2026-10-18.md) 和 `Z:\share\perf-20261018\note-wackdirect.txt`。

### 2.5 2026-10-18 混合大小写槽（§3 条目 8 的下一层）

写槽输出缓冲原来一律 1 MiB，每次投槽都为整块建 MDL：写 worker 探针 4K Q8 上 `post_us=31.4/笔`。全 64 KiB 槽把 `post_us` 压到 20.6、4K Q8 写 +33%，但 1M 写被拆成 16 片、Q8 掉 48%。最终改成混合槽：每 worker 四分之一槽保持全尺寸，其余 64 KiB；驱动按「装得下这一片的最小已投槽」选槽，拆分粒度取见过的最大槽 payload。同窗口 A/B（同驱动，只换槽策略）：4K Q8 写 13,336 → 15,876（+19%）、4K Q32 写 13,335–13,642 → 15,523（+15%）、1M Q8 写 3,971 → 3,966–4,014（持平）、读组不变；`post_us` 31.4 → 23.5（−25%）。干净构建 4K Q8 写 15,285/15,106、1M Q8 写 4,063。细节、构建身份与原始数据见 [`docs/progress/2026-10-18.md`](../progress/2026-10-18.md) 和 `Z:\share\perf-20261018\note-mixslot.txt`。

### 2.6 2026-10-18 4K 写归因、drain 候选与中块槽容量（§3 条目 8 的下一层）

- **4K 写单核归因**：4K Q8 写 12.5k IOPS 时 CPU0 约 99%（其中约 88% 内核），其余 7 个逻辑处理器基本空闲；ack 刷写线程约 0.60 核、约 55 µs CPU/flush、约 1.2 range/批；12 个写 worker 合计约 0.7 核，`stage_write` 约 17 µs/笔。刷写线程钉核没有收益：第二轮自由迁移 12.5k、钉 CPU3 10.4k、钉 CPU0 7.7k（第一轮 base 臂被噪声打低，两臂都约 14.2k，同样没有收益）。**结论：4K 写的上限是集中在 CPU0 的每笔固定内核成本，不是亲和性，也不是深度。**
- **drain 的批量等待（否掉）**：把逐槽零超时 `WaitForSingleObject` 换成每轮一次 `WaitForMultipleObjects`，4K Q8/Q32 都无可测收益；紧接着 B2 重跑的 A3 回到 B2 的量级（Q8 15,280 对 15,638），说明 A/B 的差值是窗口漂移。已回退。等待系统调用不在关键路径上——4K 写每笔约 35 µs 的 `drain` 里 `stage_write` 占约 17 µs。
- **中块高深度与大槽容量（假设否掉）**：混合槽全盘只有 24 个全尺寸槽（`large_slot_count = SlotCount / 4`），看上去会卡住 256K/1M 的 Q32。同窗口只换槽分配的 A/B（全 1 MiB 槽 vs 混合槽）：256K Q8 +2.4%、256K Q32 +3.0%（均在噪声内）、1M Q8 −0.5%、1M Q32 +7.0%、64K Q32 **+25.1%**（全大槽更差）、4K Q8 读判据同量级（19.2–21.2k 对 20.7k）。按 Little 定律，Q32 的实际在途只有约 2–3.5 笔（`吞吐 × AvgLat`），远低于 24，槽池不是容量限制；**offered depth 没有变成 in-flight depth** 才是 Q32 与 Q8 持平的原因。**决定：不改 `large_slot_count`，保留 1/4 大槽。** 同一构建在 M2 与 M3 两个时刻的 256K Q32 相差 12%，跨窗口比较不成立。实现、构建身份与原始数据见 [`docs/progress/2026-10-18.md`](../progress/2026-10-18.md)。

### 2.7 2026-10-18 读批几何与 offered depth（CDM 差距的真正来源）

- **先否掉 `read_split`**：`DiskQueueReadSrb` 在 `ReadSplitBytes==0` 时取 `splitBytes = DataLength`，即不拆；AppKernel 的 `PayloadStride` 起步值是扇区大小，但 `AkDiskReadBatchEnsureStride` 在拷贝前按事件 `DataLength` 放大，4K 读仍是一个 4K 事件。`read_split` 只影响**大于该值**的 SRB，4096 会把 1M 读拆成 256 个事件（SEQ1M Q1 读 1,401 → 91 MiB/s），所以 4K 及以下不要设。此前「默认 0 → 512 步长导致 4K 读只有 8k」的记录作废。
- **真正变量是批几何**：当时默认 `queue_depth=96 / read_workers=12` 给出每 worker 8 槽，但 CDM Q32T1 只有 32 笔处理中，12 个组平均 2.4 笔/批，批凑不满只能等 10 ms 冲刷。`AKPROBE read` 对照：`96/12` → `avgbatch=2.38`、`rt_avg_us=808`、4K Q32 读 8,054 IOPS；`96/4` → `avgbatch=5.42`（改动前）/ `180 µs`、39,593 IOPS；`32/4` → `avgbatch=7.99`、`47 µs`、58,920–64,344 IOPS。
- **改动**：默认读 worker 12 → 4；起始批大小 `min(ceil(depth/workers), 8)`，批缓冲仍按满批分配，AIMD 上限不变；回升条件由「排队读非零」收紧为「排队读 ≥ 本批已投槽数」，消除 Q32 上 8→9…24→8 的振荡（`avgbatch` 曾只有 5.7–6.1）。
- **结果**：CDM 等价 profile 的 RND4K Q32 读 8,054 → 23,119 IOPS（31.5 → 90.3 MiB/s，×2.87），Q32 写 7,879 → 18,091（×2.30），SEQ1M Q8 读 3,208 → 6,167 MiB/s（×1.92）。RND4K Q1 读 1,853 → 1,626（−12%），profile 末尾的状态压低延迟敏感用例，standalone 同构建 Q1 为 2,937 IOPS；下一步查这条状态路径。
- 实现与完整表见 [`docs/progress/2026-10-18.md`](../progress/2026-10-18.md) 的「读批几何形状与 offered depth」；原始输出在 `Z:\share\perf-20261018\split-ab\cdm-w4{,b,c}\`。
- **并发上限只有 ~16**：给 `YUMEDISK_READ_BATCH_RESULT` 临时加 `OutstandingReadCount`（未发 + 已发未完成，在 `ReadQueueLock` 内随批填满快照）后，16 个已投槽挂满时最大就是 16，后续窗口 17～25。`PendingReadCount` 不能用作并发信号：读一笔一笔到达、立刻入槽，QD32 下也常为 0。该实验字段已撤回，`RESULT` 恢复 16 字节；**协议结构一变，KMDF 与 SCSI 必须一起重编重装**（事件数组起点由 `sizeof(RESULT)` 决定，只换 SCSI 会写错偏移），并 `pnputil /restart-device` 后才加载新映像。
- **worker 扫描**（中间构建，4K 读，MiB/s / IOPS）：Q1 随 worker 数上升（4: 10.7/2.7k、8: 16.7/4.3k、12: 21.5/5.5k、16: 23.2/5.9k、32: 26.0/6.6k），Q32 在 4 个 worker 时最好（148/37.9k），16/32 个 worker 反而掉到 91–120/23–31k：同一份 offered depth 被摊得更碎。
- **自适应几何两次否掉**：①用 `ReadBatchPostLimit` 限制同时挂批的 worker 数会在卷枚举/分区表这种稀疏读上卡死整个存储栈（稀疏读等 10 ms 冲刷，空批不被冲刷，被限制的 worker 永远不再挂批），`Get-Disk`/`Format-Volume` 挂起 >120 s，只能 `rm target=all` 解卡——**任何方案都必须让每个 worker 始终各挂一批**；②`slots = ceil(outstanding/workers)` 会过冲（outstanding 含「加槽才放得进来」的读），槽数在 1～4 格振荡，`avgbatch=1.00`，Q32 掉到 11k IOPS。
- **最终保留 grow-jump AIMD + workers=4**：起始批 8，批满且排队读 ≥ 本批槽数时按每 worker 积压一次补齐，连续 3 次冲刷不满才收缩，收缩不设冷却、回升有 100 ms 限流。恢复后同一窗口实测 4K 读 Q1 14.0–18.2 / Q8 61.2–84.9 / Q32 177.6–233.2 MiB/s（45.5k–59.7k IOPS），CDM 等价 profile Q32 读 170.8 MiB/s、SEQ1M Q8 读 9,439 MiB/s。早先同逻辑测到的 95.16 属另一个窗口，跨窗口只作参考。

### 2.8 2026-10-19 写批协议（§3 条目 8 的下一层）

上一轮结论把 4K 写的下一层指到「每笔的 `drain` 与上游 SRB 提交/完成」。本轮把写路径从「每槽一次异步投递 + 每槽一条 ack」改成「每 worker 两副批、每批一次 IOCTL」，把按笔付的往返摊到批上。

- **协议**：新增 `YumeDiskCommandWriteBatch(33)`，正文 `{KernelVa, Capacity, SlotCount, SlotCapacity, GroupId}` + 槽数组，输出 `{FilledCount, PendingWriteCount}`；`SlotCount == 0` 为冲刷。KMDF/SCSI 共享头一起改，组件版本仍是 `0.1.2.0`。
- **每个 worker 两副批**：小槽批（64 KiB 槽，装 4K～64K）用 AIMD 管槽数，大槽批（1 槽，1 MiB）承接大块写；驱动按「装得下这一片的最小槽」选槽。
- **驱动侧不变量**：批在 payload 拷贝期间留在 `PostedWriteBatches`，用 `InFlight` 记「已占槽、未写完」；只有 `InFlight == 0` 且（装满 || `FlushRequested` || `CancelRequested`）才完成。装填时记录 `PendingAtFull` 并在完成时回报，否则完成时队列已空会让 AIMD 永远不生长。同容量批每占一槽就移到表尾（轮转），多笔并发写会同时填满多个批。
- **AIMD**：生长目标 = `ceil(PendingWriteCount / WriteWorkerCount)`，10 ms 限流；收缩一次最多砍一半、连续 3 次没装满才动。
- **写 ack**：一个批的全部槽入队后只唤醒一次刷写线程，刷写线程一次把队列偷空再发（此前每条入队都 SetEvent，平均每条 ack 只有 3.2 个 range）。
- **worker 数**：4。8 个 worker 在同一构建下 4K Q32 写 61.9k → 51.8k、Q8 26.4k → 19.3k、Q1 5.24k → 4.30k，单批往返从约 520 µs 拉到约 650 µs。
- **修掉的四个缺陷**：冲刷的 `SlotCapacity == 0` 被无条件校验拒绝（导致 `Format-Volume` 挂起、总线复位）；批在拷贝期间被移出列表导致每批只收到约 1.19 个槽；第一版重写丢了 `PendingAtFull` 导致 AIMD 不生长；旧生长规则会把批从 8 槽长到 10 槽，Q8 下永远填不满、每批都等 10 ms 冲刷（实测塌到 677 IOPS）。
- **同窗口结果**（Q1 → Q8 → Q32）：4K 写 5,201 / 24,701 / 56,640 IOPS，对照优化前基线 5,295 / 18,870 / 18,672；Q8 优先的顺序为 26,387 / 61,924 / 5,241。1M 写 Q1 2,656 MiB/s（基线 2,569）、Q8 3,805（基线 4,477）。同构建 4K 读 5,548 / 26,969 / 69,858。
- **收束边界**：每批往返约 520 µs = 约 250 µs 固定 + 约 15 µs/槽（批 IOCTL 完成 45～52 µs、一次 ack 约 27 µs、staging 约 5 µs、提交约 1.6 µs/槽，其余是两次线程唤醒与 SRB 往返）。Q1 写的 190 µs/笔由四次串行跳转构成，是结构下限。**与 `Y:` 的差距**：4K 写 Q1 5.2k 对 32.4k（6.2 倍）、Q8 24.7k 对 107.7k（4.4 倍）；4K 读 Q1 5.5k 对 36.1k。下一步只剩「加大每批槽数把固定部分再摊薄」或「去掉一次线程跳转」，两者都动协议往返结构，不在本轮范围。
- 构建身份与原始数据见 [`docs/progress/2026-10-19.md`](../progress/2026-10-19.md)，输出在 `Z:\share\perf-20261018\q1-probe\{final-w,diag9-w,diag9-r,diag6-w,diag7-w,diag8-w}\`。

### 2.9 2026-10-19 写 ack 合并进 WriteBatch（§3 条目 8 的下一层）

§2.8 之后写 ack 仍是一条独立命令 `YumeDiskCommandWriteAckBatch`：每批写完再发一次 IOCTL、再唤醒一次刷写线程。读路径早已把 ack 挂在读批正文里（§4.3），写路径照同样形状改。

- **协议**：`YUMEDISK_WRITE_BATCH` 增加 `AckCount` / `Reserved2`，正文变成 `[YUMEDISK_WRITE_BATCH][AckCount × YUMEDISK_WRITE_ACK_RANGE]`；新增 `YUMEDISK_WRITE_BATCH_REQUEST_SIZE(ackCount)` 表示请求正文大小，与表示输出缓冲的 `YUMEDISK_WRITE_BATCH_SIZE` 分开。`YUMEDISK_WRITE_BATCH_MAX_ACKS = 64`，结果增加 `AckFailureCount` / `AckFailureStatus`，组件版本 `0.1.3.0`。KMDF 校验 `PayloadLength` 必须**等于** `REQUEST_SIZE(AckCount)`，不是「不小于」——正文与头部不一致直接拒绝。
- **应用**：每个批上下文带 `Acks[64]`。完成时把本批真正填过的槽逐个转成 ack range 存起来，下一次投递捎带；投递失败可重试时保留这批 ack，投递成功清零（驱动在挂槽之前已经结算过它们）。
- **驱动**：`DiskHandleWriteBatchIoctl` 在挂本批槽之前先结算捎带的 ack，结算体从原 ack IOCTL 的循环里提成 `DiskSettleWriteAckRange`，两处共用；完成的 SRB 先挂 `DeferredWriteCompletions`，放锁后统一完成。失败明细写进结果记录，应用按 `AK_STATUS` 记账。
- **结果**（最终构建，Q8 优先顺序）：4K 写 Q1 5,776 / Q8 27,553 / Q32 72,399 IOPS，1M 写 Q1 2,776 / Q8 4,144 MiB/s；Q1 → Q8 → Q32 顺序为 5,501 / 23,531 / 62,369、2,812 / 4,116。相对上一版（5,522 / 27,676 / 69,060 / 2,758 / 3,870）：Q32 +4.8%、Q1 +4.6%、1M Q8 +7%，Q8 在两种顺序下都在历史区间内。四计数全 0。
- **探针**：`wack batches=0 full=0 ranges=0`——独立 ack 刷写线程整场一次都没被用到，它现在只为未使用的旧逐槽路径保留。写 worker `avgbatch=3.09–3.10`、`avg_rt_us 574–579`；路径探针 `call_driver_us=44.15`、`completion_us=49.10`、`ack_us=27.42`。
- **批几何 A/B（否掉）**：把 `DEFAULT_WRITE_WORKER_COUNT` 从 4 改成 2，AIMD 在 Q32 下把每批从 8 槽长到 16 槽，即「2 × 16」对「4 × 8」。同窗口两次：4K Q1 4,690 / 4,910、Q8 27,281 / 26,733、Q32 65,160 / 68,572，全部低于 4 × 8 的 5,522 / 27,676 / 69,060；1M Q8 的 4,177 / 4,350 MiB/s 落在 4-worker 历史区间 3,697–4,641 内，不构成差异。**保留 4 × 8**，实验改动已回退。
- **读行没有回归**：最终读 4,793 / 24,320 / 54,936 IOPS；同窗口 `Y:` 控制组 39,438 / 120,619 / 148,588（历史 36,144 / 119,965），环境不慢；而同一构建的读值历史上就有 3,587–5,548 / 15,656–26,969 / 45,455–69,858 的波动，当前值在区间中部，属样本噪声。
- 构建身份与产物：应用 `rust-cli-ackmerge-final.exe`（`aa277cdd…8717`），驱动包 `Z:\share\perf-20261019-wbatch\pkg7\`（KMDF `e9926f9f…401a`、SCSI `f935ee8e…266d`，装为 `oem91.inf` / `oem92.inf`，服务实际加载的镜像哈希与包一致）。输出在 `Z:\share\perf-20261019-wbatch\`（`final-ackmerge-w`、`final-ackmerge-q8first`、`final-ackmerge-r`、`final-ackmerge-probe.txt`）。

### 2.10 2026-10-19 写路径直连媒体（§3 条目 8 的下一层）

§2.9 之后写路径是三份拷贝：SRB → 槽（驱动）、槽 → 池缓冲（应用 staging）、池缓冲 → media（提交线程）。读路径只有一份：ack 带 `PayloadVa`，微端口在结算 ack 时从 media 直接拷进 SRB。本轮把写路径改成同一形状的反向版本。

- **协议**：`YUMEDISK_WRITE_ACK_RANGE` 增加 `SourceVa` / `MediaVa` / `DataLength` / `Reserved` 与 `YUMEDISK_WRITE_ACK_FLAG_DIRECT`；组件版本保持 `0.1.2.0`，整条优化主线统一用这个版本，协议字段变化不再涨版本。
- **驱动**：`DiskSettleWriteAckRange` 在 DIRECT 且 `IoStatus` 成功时，先校验两个地址与长度（`<= 1 MiB`）再 `RtlCopyMemory(MediaVa, SourceVa, DataLength)`。拷贝跑在提交批 IOCTL 的线程上（与应用传的 `KernelVa` 同一进程上下文），先于 SRB 完成，因此 OS 看到写完成时媒体已经是新数据。同一函数里的 ack 记账与完成逻辑不变。
- **应用**：`AK_DISK_OPS` 增加可选的 `write_target` / `release_write_targets`（成对校验）。暂存已填槽时先要媒体地址：拿到就跳过池缓冲与 `stage_write`，ack 里只带地址；拿不到就退回 staging + 提交。`Media` trait 增加 `target_ptr`（默认 `None`），`DenseMem` 返回一次性定长 `Vec<u8>` 的稳定地址。
- **租约互斥**：读源与直写各持一个计数，各自递增后检查对方计数是否为 0，冲突即回退。两边不可能同时成功，读源指针不会与直写拷贝别名；冲突时读退回 `read_bytes`。
- **持有与归还**：媒体范围一直持有到承载该 ack 的下一次投递完成（此时微端口已拷完）；投递失败可重试则继续持有；关闭时把已投递与未投递计数一并归还，避免计数泄漏把读路径永久挡住。
- **结果**（Q8 优先顺序）：4K 写 Q8 28,472（+3.3%）、Q1 5,607（−2.9%）、Q32 63,751（上轮 72,399 为单次高值，本轮重复 69.7k / 64.6k，仍在 56.6k–72.4k 区间内）；1M Q1 2,901 MiB/s（+4.5%）、1M Q8 5,442（+31.3%，连测三次 5,372 / 5,060 / 5,668，均值 5,367）。Q1 → Q8 → Q32 顺序为 5,486 / 29,380 / 63,709、2,846 / 4,635。
- **一致性**：64 MiB 随机文件写入 `X:` 再读回 SHA-256 一致；`stats` 四计数全 0；写侧探针 `stage_calls=0`、`pool_miss=0`，提交线程 `avg_us=0.2`、`busy_pct<=0.3%` 只剩空转。同窗口读 5,427 / 28,481 / 61,986 IOPS 没有回归。
- 构建与原始数据见 [`docs/progress/2026-10-19.md`](../progress/2026-10-19.md) §7，输出在 `Z:\share\perf-20261018\q1-probe\dw-{w,q8first,r}\` 与 `Z:\share\perf-20261019-wbatch\dw-repeat\`。

### 2.11 2026-10-19 读批空闲提前完成与填批顺序（§3 条目 9）

读批原本只在填满或应用发冲刷命令时完成。驱动软件队列里已经没有等待发槽的读时，最后几笔读仍要等应用的冲刷窗口（10 ms 起）。这一轮在注册路径上补一次提前完成，并把微端口的选批顺序改成先填已经动过的批。

- **协议**：`YUMEDISK_READ_BATCH_RESULT.EventCount` 最高位改作 `YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE`。带这一位表示「驱动因队列见底而收批」，不是填满，也不是应用冲刷。
- **驱动**：应用投递读批、`DiskDrainReadSlots` 把排队读填进去之后，`DiskCompleteIdleReadBatch` 在锁内确认没有待发读，再把这副批从投递表摘下、按 `EventCount | FLAG_IDLE` 写结果、在锁外完成。只收这一副：统一冲刷所有半满批会让高并发下的批越来越小。空批留在投递表里继续等读。
- **应用**：完成处理把标志位从事件数里去掉，并透传给 worker；带标志的部分完成不计入收缩连续计数。它只说明此刻没有更多读，不说明批比真实并发大。
- **选批顺序**：`DiskReservePostedWriteBatchLocked` 在同容量候选里改成优先填 `NextSlot` 最大的批，填满再换下一副；容量不同时仍取最小容量。
- **结果**：4K 读 4,793 / 24,320 / 54,936 IOPS → 6,754 / 35,971 / 77,779（+41% / +48% / +42%，两次取样）。4K 写 5,607 / 28,472 / 63,751 IOPS → 5,446 / 26,465 / 59,875，1M 写 Q1 2,901 → 2,759 MiB/s、Q8 5,442 → 5,561 MiB/s；写行在历史区间内。
- **否掉的两项**：每 worker 四副批（2 小 2 大）在轮转填批下 4K Q32 写只有 19.5k IOPS，改成先填后回到 52–62k，与两副批持平，结构回退到 1 小 1 大；阻塞前自旋 50 µs 的读行 24.5 / 124.7 / 268.0 MiB/s，关掉后 25.9 / 132.4 / 277.0 MiB/s，没有收益，代码已删。
- 实现与原始数据见 [`docs/progress/2026-10-19.md`](../progress/2026-10-19.md) §8，输出在 `Z:\share\perf-20261019-idlecomp\`。

### 2.12 2026-10-19 客户端介质补齐直写指针（用户报告的 1M Q8 写回退）

用户经 `tauri-client` 建的 1 GiB denseMem 盘在 CrystalDiskMark 上 SEQ1M Q8T1 写只有
3,026.89 MB/s，而 CLI 路径能到 5–6 GB/s。原因不是驱动或批几何：客户端的
`DenseMemoryMedia` 从未实现 `Media::source_ptr` / `Media::target_ptr`，`BackendRust`
在两者返回 `None` 时按设计退回 staging 与单线程提交；`rust-cli` 的 `DenseMem` 从 §7
起就有这两个钩子，所以此前所有直连写测量都只覆盖了 CLI。把 CLI 的 `target_ptr`
临时改成 `None` 即可在同驱动、同命令下复现 2,591 MiB/s，改回后 5,642–5,767 MiB/s；
客户端补上钩子后端到端回到 4,740 / 5,435 MiB/s（无预热单轮 4,293）。`SparseMemoryMedia`
的页跨页不连续；§2.13 起页内范围也能直连，跨页仍回退。交付的客户端
`Z:\share\perf-20261019-cdm\tauri-client-fixed.exe`（`a41e7229…0796b`），驱动与
`0.1.2.0` 版本不变；实现与数据见 [`docs/progress/2026-10-19.md`](../progress/2026-10-19.md) §9。

### 2.13 2026-10-19 客户端与 rust-cli 的 BackendRust/AppKernel 契约对齐

逐项对照 `tauri-client` 与 `rust-cli` 对 BackendRust/AppKernel 的调用面，`open` /
`close` / `set_session_config`、创建与移除磁盘、数据变更通知、三类轮询的接口集合与
语义等价；实际差异集中在介质与构建配置，已按 rust-cli 对齐：

- `NetworkMedia` 移植 rust-cli 实现：`NetworkCacheDefaults`（脏块扫描 500 → 50 ms）、
  `MediaPath::Direct`、`CacheActivitySnapshot::is_busy()`、缓存/网络 I/O/终止丢盘的
  诊断记录与快照注册；保留客户端 `configured_read_only` 与终止态防误判。
- `SparseMemoryMedia` 增加页内范围的 `source_ptr` / `target_ptr`，跨页仍返回 `None`。
- `network_core` 的 `test-support` 从普通依赖移到 dev-dependencies，release 不再
  携带测试支撑代码。
- 网络盘 `DiskConfig.read_split_bytes` 固定为 `0`。

客户端专属语义（`friendly_name`、`SessionConfig` 持久化、`Broken` 后关闭 context、
网络缓存默认关闭、`Drop` 关闭重连会话）保留并记录在 progress §10.1。
`cargo test --release --lib` 112 passed，release 构建无警告；本地 denseMem 数据面
未改动，§2.12 的 1M Q8 与 4K 数据继续有效。细节见
[`docs/progress/2026-10-19.md`](../progress/2026-10-19.md) §10。

## 3. 工作内容

1. 压每笔读的固定开销。ep2 把 work item 跳转和 `System` worker 线程上那次同步代理从每笔读的路径上去掉了（§2.2 的表），`SubmitQueueTicks` / `IrpPrepTicks` 现在恒为 0。剩下的账按实测：
   - 一笔读一次提交往返，45.14 µs，全部记在提交线程（`rust-cli` 读 worker）上。换来的是 4K 随机读 Q1T1 3238.70 → 8326.59 IOPS、Q32T1 14083.53 → 22232.64～22733.14 IOPS（§2）。
   - 一笔读一次配槽加完成回投，37.99 µs，其中 37.30 µs 是 KMDF 完成回调里的 `WdfRequestCompleteWithInformation`；按 `CompletionTicks` 的均值判，这一段记在读 SRB 到达的线程（`System`）上。
   - 应用侧读 worker 有约 92% 的时间在等（§2.2），上限已经不在应用线程上，在每笔一次的这两个数上。
   - 第二步（已完成）：投槽和 ack 合成一条合并命令，一笔读一次应用↔内核往返，过程见 [`docs/progress/2026-10-16.md`](../progress/2026-10-16.md)。
   - 第三步（已完成）：直接控制端点，`SubmitRoutine` 调在提交者栈上，删掉 work item 和 `IoAllocateIrp`。两版驱动的身份与 A/B 见 §2。
   - 第四步（**已完成**，2026-10-17）：(a) 配槽来源计数器（合并命令内配槽 / 读 SRB 到达时配槽）、(b) 结算与登记的拆分计时，重编 `YumeDiskSCSI` 后从 `AKPROBE path` 的 `pair_reg=` / `pair_srb=` 读。**更正**：这里原本写的是复用恒为 0 的 `SubmitQueueTicks` / `IrpPrepTicks`，但这两个字段连同 `Samples` / `CallDriverTicks` / `CompletionTicks` 都被 KMDF 的 `ControlPublishPathProbe`（`YumeDiskKMDF/control/ioctl.c:179`）覆盖，微端口只能写自己那四个（`AckApplyTicks` / `AckApplySamples` / `PairTicks` / `PairSamples`）——而那四个在 §3 条目 4 的诊断构建里已经被八个失败原因计数器占满。所以两者分两次构建。条目 4 已完成并把那批计数器撤掉，那四个字段现在空着。实测（健康窗口，1.1.4 构建，4K 随机读 Q32T1 30630.72 IOPS）：`pair_reg=2835`（0.51%）对 `pair_srb=552465`（99.49%），合计等于 12 个 worker 的 `served` 之和；带拆分计时的中间构建在另一窗口读到 `pair_reg=15` / `pair_srb=867676`（0.002% / 99.998%）、`settle_us=48.19` / `register_us=0.60`。**结论：配槽几乎全部发生在读 SRB 到达那一刻，合并命令里那次顺手配槽只在 0.5% 以内的情况才找到已经在等的读；登记 0.6～0.79 µs/笔很便宜，结算 36～48 µs/笔（受干扰窗口，按 2.06 倍折算健康窗口约 18～23 µs）是每笔读的主要内核成本，且其中包含 12 个 worker 争 `ReadQueueLock` 的排队。** 拆分计时读完即撤，现行构建只留两个来源计数器，`raw=` 后两项无人写。实现与两个窗口的原始数据见 [`docs/progress/2026-10-17.md`](../progress/2026-10-17.md)。同窗口复测表明 2026-10-17 11:28–11:50 那段「13～15k」是整机层面掉速（原基线二进制和 `C:` 同样掉、`Y:` 正常、无改动自行恢复），与代码无关，细节见 §7。
   - 第五步（**部分完成**，2026-10-17）：把「一笔读一次完成回调 + 一次提交往返」摊到一批上。实际落地的是**一条**合并命令 `YumeDiskCommandReadBatch`(32)：正文 `{AckCount, SlotCount}` + `AckCount` 条 ack，驱动在同一次调用里先结算上一批、再挂本批的槽，一次提交一次完成（§4.3 已按实际实现改写）。批大小 `N = ceil(QueueDepth / ReadWorkerCount)`，收缩由冲刷命令带回的 `EventCount` 驱动、增长由驱动回报的 `PendingReadCount` 驱动。
     - **Q32T1 判据满足**：depth=32/workers=4，100627.72 IOPS / 393.08 MiB/s / 0.195 ms（3 次中位，另两次 101023.42、95117.14），是 40000 目标的 2.5 倍、1.1.4 基线 22733 的 4.4 倍。探针 `avgbatch=7.95 maxbatch=8`、`call_driver_us=66.01`、`completion_us=24.06`、`pair_reg=12709` 对 `pair_srb=4473261`，四个拒绝/重复计数全 0。按批 8 摊，提交往返 66.01/8 ≈ 8.3 µs/笔、完成回投 24.06/8 ≈ 3.0 µs/笔。
     - **Q1T1 判据不满足**：depth=1/workers=1 为 6324.05 IOPS（0.133/0.223/0.157 ms，中位 0.157），默认 96/12 为 5325.54（5 次 0.183～0.190 ms），96/1 为 6045.97，对照 1.1.4 的 8326.59 / 0.119 ms。同窗口 `Y:` 只有历史值的 0.67～0.73（4K Q1 28230.44 对 38535.0、Q32 124677.04 对 185395.3），按 0.73 折算后仍在 7295～8663 的边缘，默认配置偏低。
     - **1M 顺序读回退**：Q1T1 1494.61 MiB/s / 0.666 ms、Q8T1 4019.97 / 1.846 ms，对照 1.1.4 的 2844.54～2956.40 / 6580.89～6783.44；按 `Y:` 的 0.67～0.69 折算后仍低 10%～25%。1M 每批的应用侧成本实测 `issue_us` 444 µs、`drain_us` 345 µs（批 1.56 笔），这段时间设备没有槽可用。
     - **结论与结构原因**：摊销在 Q32 上兑现，但 Q1T1 与 1M 判据没兑现，不硬凑。原因是「一套上下文只有一个挂起批」把「已投出的槽数」钉死成「实际并发」：批完成时槽随 owner 一起消失，应用要跑完拷贝和下一次提交才补回来，这段串行时间里有效队列深度下降；旋转填批又要求批大小收敛到 `并发 / (worker 数 × 上下文数)`，缩批之后槽池必然等于并发，没有余量。Q1 下批退化为 1，提交往返重新回到关键路径。第六步是补槽池余量（见下），本轮不实施。完整矩阵、两次蓝屏的根因与修复、完整性结果见 [`docs/progress/2026-10-17.md`](../progress/2026-10-17.md)。
   - 第六步（**已完成**，2026-10-17 16:50–17:05，判据部分满足）：**给每个读 worker 保留多于一份的挂起批**。`AK_READ_BATCH_CONTEXT_COUNT` 改成 2，每 worker 启动时两份上下文都投出去，完成一份就结算并立刻补投，已投出的槽数是实际并发的两倍。填批策略没有用纯 FIFO，而是**按 worker 分组轮转、组内表头优先**：`YUMEDISK_READ_BATCH.Reserved0` 改成 `GroupId`（= worker 下标 + 1，0 表示不分组回退 FIFO），驱动在 `YUME_DISK_QUEUE_STATE` 里记 `LastReadGroup`，`DiskDrainReadSlots` 每次从上一个组之后按组号循环找有空格子的组、组内取链表最靠前的那份批，未满的批插回表头。纯 FIFO 在两组上下文交错挂进同一个表时仍会把读摊到两份上下文上（第一版实测 `avgbatch=4.99`、Q32 掉到 57–80k）；分组之后同一 worker 的两份上下文只有表头那份收读，另一份纯粹是槽池余量。这也让 `GroupId==0` 成为可回退的旧语义。
     - **填批稀释修好**：depth=32/workers=4 的四个 worker 都是 `slots=8 avgbatch=7.99 maxbatch=8`（第一版双上下文 + 纯 FIFO 是 4.99），Q32T1 三次 83961.99 / 83546.87 / 83572.10 IOPS（0.284/0.286/0.286 ms），离散度从第一版的 52k–100k 收到 0.5% 以内。
     - **Q32T1 判据不满足**：83.6k 对第五步的 100.6k。按批成本与第五步一致（`call_driver_us=64.64` 对 66.01、`completion_us=26.24` 对 24.06、`avgbatch=7.99` 对 7.95），且本窗口 `Y:` Q32 为 179894.46 IOPS（第五步窗口是 124677.04），环境在 `Y:` 上并不更慢。4K Q8T1 也从 48197.54 掉到 39132.37（`avgbatch=2.00` 不变），Q1T1 持平（depth=1/workers=1 6282.87 对 6324.05，默认 96/12 5526.63 对 5325.54）。当时的判断是「每 worker 两份上下文在 depth ≥ 8 时多付一次提交往返的份额、没有换回吞吐」。**这个判断随后被单变量实验否掉**（见下一条），第二份上下文并不是 Q32 掉下来的原因，只是也没有带来收益。
     - **1M 明显改善但未回到 1.1.4**：Q1T1 1877.48 MiB/s（第五步 1494.61，目标 2844.54）、Q8T1 5339.34（第五步 4019.97，目标 6580.89）；第一版双上下文 + FIFO 在 1M Q1 上掉到 830～1247，分组后这个塌陷消失。探针 `slots=2 avgbatch=1.56 maxbatch=2`、`call_driver_us=71.45`、`completion_us=33.51`。
     - **判据汇总**：Q1T1 ≥ 8326.59 未达到（6283/5527），1M Q1/Q8 回到 1.1.4 量级未达到（1877 对 2844、5339 对 6580），Q32T1 不低于 100k 未达到（83.6k）。三个判据分别差 25%、34%/19%、17%。不硬凑，下一步的改法见下面「第六步之后的判断」。
     - 完整矩阵、`Y:` 同开机对照、探针与完整性结果见 [`docs/progress/2026-10-17.md`](../progress/2026-10-17.md) 的「条目 1 第六步」一节，原始输出在 `Z:\share\perf-20261017\item16-grouped-fill.txt`。
   - 单变量实验（**已完成**，2026-10-17 17:20–17:45）：只把 `AK_READ_BATCH_CONTEXT_COUNT` 从 2 改回 1，驱动与分组填批原样（`YumeDiskSCSI.sys` 仍是 `b8195a2e…d43370`），只换 `rust-cli-20261017-172000.exe`（`7019554c…3daaa8`）。
     - **假设被否掉**：一份上下文下 Q32T1 是 83831.87（80.2k–84.7k）对两份的 83572.10，Q8T1 39258.30 对 39132.37，`avgbatch` 都还是 7.99，`maxbatch=8`；而且 `rt_avg_us` 从 85.2 降到 37.5。第二份上下文既不是 Q32 掉到 83k 的原因，也没换来吞吐。Q1T1 6064.85 对 6282.87（同窗口 `Y:` 36811/37330 与上一窗口 36930/36970 一致，属抖动）。
     - **代价在 1M Q8**：一份上下文下 1M Q1T1 1679.34 MiB/s（两份 1877.48）、Q8T1 4865.27（两份 5339.34，-9%，同窗口 `Y:` Q8 也慢 3%）；探针 `avgbatch=1.39`（两份 1.56）、`call_driver_us=149.26`（两份 71.45）。结构原因：单上下文时 worker 无法在上一批 1MB 载荷还在驱动里拷贝时就把下一批的槽挂上去。
     - **决定：最终配置取「每 worker 一份上下文 + 分组填批」**。Q32/Q8/Q1 不吃亏、`rt_avg_us` 更好、内存与停机簿记减半；1M Q8 的 -9% 作为简化循环的代价记在账上。源码树已停在这个配置，装机也是这一版。完整矩阵、探针、同窗口 `Y:` 对照与完整性见 [`docs/progress/2026-10-17.md`](../progress/2026-10-17.md) 的「单变量实验」一节，原始输出在 `Z:\share\perf-20261017\item16b-single-context.txt`。
   - 第七步：读路径分段计时（**已完成测量**，2026-10-17 18:00–18:30）。应用侧把 `issue_us` 拆成 `build_us` + `submit_us`，微端口把 `call_driver_us` 拆成 `ack_us`（含载荷拷贝与 SRB 完成）+ `register_us`，KMDF 临时拆开 `WdfRequestCompleteWithInformation` 与会话释放；每次测量前 `pnputil /restart-device ROOT\SCSIADAPTER\0000` 清零累加器。
     - **4K Q1T1（160 µs/笔）**：`build 0.4` → `submit 46.4`（其中 ack 35.8、register 0.8、ioctl 进出约 10）→ `completion 39.7`（`WdfRequestCompleteWithInformation` 本身 39.65，会话释放 0.06）→ `drain 3.3` → 未归因约 70（读 SRB 到达 + 存储栈 + 线程唤醒）。应用组包没有优化空间；剩下的是两次按批付的 IRP 完成，Q1 下无法摊销。
     - **1M Q1T1（476 µs/笔，2090 MiB/s）**：`submit 415`/批（其中 ack 约 363/批 ≈ 217/笔的 1 MiB 驱动侧拷贝 + 36 的 SRB 完成）、`drain 228`/批（≈ 137/笔的应用侧 media→批缓冲拷贝）、`completion 52`/批。两次 1 MiB 拷贝合计 354 µs/笔，正好等于 2844 MiB/s 目标的 351 µs/笔。
     - **1M Q8T1 本窗口 6694–6942 MiB/s，第一次越过 6580**；但同窗口 `Y:` 1M Q1 比 17:20 窗口快 15%、Q8 只快 3%，其中有环境成分，需要在下一个窗口复测确认。
     - 完整分段、四轮原始数据和 `Y:` 对照见 [`docs/progress/2026-10-17.md`](../progress/2026-10-17.md) 的「条目 1 第七步」一节，原始输出在 `Z:\share\perf-20261017\item17-read-cost-split.txt`。
   - 第七步的下一步：**ack 直接指向媒体内存**（**已完成**，2026-10-17 19:50–20:40）。做法：`YUMEDISK_READ_BATCH_ACK.PayloadVa` 非 0 时驱动直接从该地址把载荷拷进 SRB，`PayloadOffset` 不参与；协议版本当时升到 1.3.0（2026-10-18 收敛：优化开始 `56d18906` 为 0.1.1.2，整轮按一个版本增量统一收为 0.1.2.0，见进度文档）。应用侧 `AK_DISK_OPS` 新增 `read_source` / `release_read_sources`：每次成功交出一个媒体指针就记一个租约，这批 ack 真正投出去（直连端点在提交者线程上已拷完）之后归还；staging 覆盖层压到这笔读的区间时 `read_source` 返回 `NOT_SUPPORTED`，仍走原拷贝路径。`BackendRust` 侧 `Media::source_ptr` 只由 denseMem 实现，`commit_disk_runtime_staging` 在写锁内等 `media_readers` 归零（`try_write` 轮询 + 2 s 上限，超限拒绝这次提交而不是让读看到撕裂的数据）。
     - **1M Q1T1：476 → 351 µs/笔**。depth=8 workers=4：2847.89 MiB/s（0.350 ms），同几何基线 2100.27/2082.17（0.475/0.479），×1.356；depth=1 workers=1：3383.13 MiB/s（0.295 ms）。同窗口 `Y:` Q1 8947.13 对 8844/8625，只快 1–4%，校正后仍 ×1.33。
     - **1M Q8T1：6694–6942 → 12278.93 MiB/s**（0.531 ms），×1.77–1.83；同窗口 `Y:` Q8 13062.02 对 12619/13075（±1–4%，环境无变化），X 已到 Y 的 94%。
     - 分段：1M Q1 的 `submit` 415 → 142 µs/批（驱动侧 1 MiB 拷贝 217 → 123），`drain` 228 → 2.6 µs/批（应用侧那一次 1 MiB 拷贝消失）。
     - **4K 不变**：Q32 85267/86495/84829（基线 84673/80180/83832）、Q8 41477/41162/41584（基线 40288/39258/38593）、Q1 6259–6464（基线 6041–6452）。本窗口 `Y:` 4K 比上一窗口快 11–20%，所以 +3–8% 落在环境漂移里，结论只记「不慢」：4K 的驱动侧 ack 仍是约 36 µs/笔（与改动前的 35.7/35.8 一致），应用侧只是少拷 4 KiB。
     - **写路径压力**：4K 混合读写 70/30 Q8 跑 20 s，20983 IOPS，无挂起、无提交被拒，`command_failures`/`protocol_failures`/`responses_dropped`/`session_notices_dropped` 全 0；写后文件在 `fsutil volume dismount` 前后 SHA-256 一致。
     - 完整性：32 MiB 与 7777777 字节随机文件三处一致（`b223c669…5669e` / `581f39d5…882ad`），`disk` Event 11 为 0。原始输出在 `Z:\share\perf-20261017\item18-direct-ack.txt`。
   - 下一步（待定）：4K 的两次按批付的 IRP 完成（35.8 + 39.7 µs）仍是 Q1 的架构上限；1M Q8 已经贴住 `Y:`，读路径再往下只剩「每笔一次线程交接」这条假设本身，先不做。
   - 4K Q1 的两次 IRP 完成（35.8 + 39.7 µs）不打算用「改成共享内存环 + 轮询」去动，超出本轮范围，先记录为架构上限。
2. 缩短 `RwLock<DiskRuntime>` 的独占持有时间，让数据面读写不再和媒体提交在同一把锁上互等（**已完成**，2026-10-17 22:15–23:50）。
   - 动因（2026-10-17）：写吞吐完全不随队列深度上升——4K Q8 → Q32 为 12385 → 12818 IOPS，1M Q8 → Q32 为 1892 → 1944 IOPS 而延迟 4.166 → 16.392 ms（§2.3），符合一个单线程串行段；1M 的 514 µs/笔约等于 1 MiB 以 2 GiB/s 单线程拷贝。先按条目 1 第四步的窗口化计时确认串行段在 `commit_disk_runtime_staging` 的写锁内，再拆锁。
   - 第一步（已完成，本轮之前）：写槽到 staging 的那次 1 MiB `to_vec` 移到拿锁之前。探针 `AKPROBE media` 读到 `stage_lock_us` 859.58 → 181.80、`stage_body_us` 94.09 → 1.28；1M 写 Q1 967.50 → 1024.08 MiB/s、Q8 1627.19 → 2090.27，4K Q32 写 10758 → 10842（基本不变）。
   - 第二步（**本轮完成**）：提交的媒体拷贝也移到锁外。拿到写锁、`media_readers` 归零之后，在同一个临界区里把媒体实例从 `DiskRuntime` 取出（`instance = None`）、置 `media_copy_active`、取出 staging 记录，然后放锁再拷；读侧在 `host_read_bytes` / `host_read_source` 看到这个标记就短暂重试（先 `yield_now`、后退到 50 µs 睡眠），拷完重新拿写锁放回实例、清标记，失败才把记录放回 store。`StagingStore::commit_locked` 拆成 `take_record_locked` / `put_record_locked`。
   - 结果：1M Q8 的 `stage_lock_us` 893.31 → 0.42（另一轮 0.23），`commit_body_us` 296.18 → 224.85；1M Q1 的 189.25 → 114.95。**吞吐没有明显变化**（同窗口 1M Q8 老 2076.65/2102.48 对新 2116.17/2360.07，最终构建 2306.73/2271.78；Q1 977.72/986.12 对 990.43/966.99），**写延迟 2.8 → 1.65–1.88 ms（约 −34%）**；4K Q32 写 11520/11602 对 10842，4K Q32 读与混合 70/30 都在 item18 的离散范围内；四计数全 0，哈希三处一致。**结论：原来那 0.9–1.0 ms 的等锁时间摊在延迟里，不是吞吐的上限**；吞吐的下一层上限是每笔 1 MiB 的三次拷贝与单条 signal 线程上的提交，转条目 6。临时探针已撤。实现与原始数据见 [`docs/progress/2026-10-17.md`](../progress/2026-10-17.md) 的「条目 2」一节，输出在 `Z:\share\perf-20261017\item19-commit-off-lock.txt`。
3. 判断 `YumeDiskSCSI` 与系统内存盘 `Y:` 的剩余差距来自哪里（**已完成**，2026-10-17）。同一次开机内 12 组同尺寸对照见 §2.3：4K 随机读 Q32T1 30799.5 对 185395.3 IOPS（6.0 倍）、Q1T1 7245.7 对 38535.0（5.3 倍）、1M 顺序读 Q1T1 2632.4 对 6058.8 MiB/s（2.3 倍）、Q8T1 6558.7 对 7222.6（1.1 倍）；写组差距更大，4K 随机写 Q32T1 12817.6 对 151704.0（11.8 倍）、1M 顺序写 Q8T1 1892.2 对 7972.9（4.2 倍）。读的差距是每笔一次提交往返加一次完成回投的固定成本（平台 32.5 µs/笔，应用侧 42 µs CPU/笔），1M 读剩下的差距是应用侧两次拷贝（668 µs/MiB）；写的差距来自完全不随队列深度上升的单线程串行段（§3 条目 2）。
4. 定位 ep2 臂上 4K 随机读的 SRB 错误完成（**已完成**，根因是 `DiskHandleScsiCdb` 在入队之后才标 PENDING，见本条末的结论）。2026-10-16 的事件日志里 `disk` 提供程序 Event 11（控制器错误）共 2430 条：ep2 两次臂 2429 条、base 臂 1 条。ep2 的 6 组 4K 随机读每次都出现，1M 顺序组基本为零。抽样解码 12 条的 CDB 全是 `28 00 <LBA> 00 00 08 00`（READ(10)，8 块 = 4096 字节），LBA 随机且都在 DiskSpd 那个 256 MiB 文件范围内；按 IOPS 折算约 0.05%～0.23% 的 SRB 被以错误状态完成，存储栈重试后成功，所以 DiskSpd 的 `total:` 行看不出来（延迟尾部 3-nines 1.85 ms、max 24 ms 量级）。整窗口 0 条 Event 129（总线复位）、0 条 Event 153（LBA 0 重试）。当时的假设是驱动侧只有 `DiskApplyReadAck`（`queue/read/read.c:403`，`DataLength` 或 `KernelVa` 与应用侧 ack 不符）和 `DiskQueueReadSrb` 末尾的分段校验（`blockOffset != BlockCount`）两条路能把错误交给 SRB，做法是把 §3 条目 1 第四步要复用的那两个字段记成失败原因和当时的入参，重编 `YumeDiskSCSI` 后重跑 4K 随机读。**这个假设不成立**：两处失败路径在判别构建里计数全为 0，状态 6 是 `DiskHandleExecuteScsi` 把同一笔 SRB 完成了第二次才写出来的，过程见本条末的结论。§3 条目 1 第五步的结构改动因此不再被本条挡着。

  **进展（2026-10-16 傍晚：先收窄候选，再上判别构建）**

  - 事件正文里恒为 6 的那个字节是 `SRB_STATUS_INVALID_REQUEST`，而 `DiskMapNtStatusToSrbStatus`
    （`YumeDiskSCSI/core/protocol.c:36`）只在**精确等于** `STATUS_BUFFER_TOO_SMALL` /
    `STATUS_INVALID_PARAMETER` / `STATUS_INVALID_DEVICE_REQUEST` 时给出这个映射。应用侧 media
    读失败返回 `AK_STATUS_UNSUCCESSFUL`（0xC0000001），走 default 得 `SRB_STATUS_ERROR`（4）——
    事件里 2430 条全是 6，说明**不是**「应用报 media 读失败」。
  - 应用侧读不出来这条也基本排掉：denseMem 是整块 `vec![0; size]`
    （`rust-cli/src/cli/local/memory/media.rs:26`），`read_locked` 只在越界/溢出时报错，未写区域
    返回零；staging 是纯覆盖层（`BackendRust/src/staging.rs:67`，不改 `host_read_bytes` 的返回值）；
    读槽上下文是**每线程私有**（`AppKernel/src/disk/ak_disk.c:2393`、`2450`：12 个 worker 线程各自
    `AkAllocZero` 自己的 8 个槽，QueueDepth=96），不存在同槽跨线程竞争。
  - 剩下能产生 6 的路径只有五条，做了一次只重编 `YumeDiskSCSI` 的判别构建：`DiskApplyReadAck`
    的 `DataLength` 不符、`KernelVa == 0`、`DiskQueueReadSrb` 的 `blockOffset != BlockCount`、
    `scsi.c` 的 CDB 解析失败，以及「应用 ack 自己带了 `STATUS_INVALID_PARAMETER`」（`AkDiskCopyReadData`
    的容量校验或 `host_read_bytes` 的越界校验，会原样透传上来）。
  - （**下面这段映射只对 `driver-pkg-20261016-failcnt` 那一版构建有效，已被后续两轮构建取代，
    诊断计数器也都已移除；见本节末的收敛结论。**）计数器放在微端口自己那四个探针字段里（应用侧
    `AKPROBE path` 直接能读，**不用重编 rust-cli**），每个字段两个 32 位计数器，低位在前：
    `AckApplyTicks=[AckSeen:AckLength]`、`AckApplySamples=[AckInvalidParam:AckOtherStatus]`、
    `PairTicks=[QueueSplit:CdbParse]`、`PairSamples=[AckPayloadVa:SlotEvent]`。即 `raw=` 的第 5、6 项
    就是前两者，`ack_apply_n=` / `pair_n=` 是后两者（各取低 32 位与高 32 位）。
    这个构建里 `ack_apply_us` / `pair_us` 无意义（QPC 累加被计数器顶掉），只看这四个字段。
  - 计数器是**驱动加载期累计**，跨拆盘不清零，同一次加载里连做几轮要相减。
  - 构建与部署：`msbuild windows/YumeDiskSCSI/YumeDiskSCSI.sln -t:Rebuild -p:Configuration=Release
    -p:Platform=x64 -p:ApiValidator_Enable=false`（用 `C:\opt\MicrosoftVisualStudio\2026\…`
    的 MSBuild，WDK 10.0.28000.0），WDK 构建自带签章与 `Inf2Cat`，产出
    `windows/YumeDiskSCSI/x64/Release/YumeDiskSCSI/{YumeDiskSCSI.sys,inf,yumediskscsi.cat}`；
    包 `Z:\share\driver-pkg-20261016-failcnt\`（KMDF 沿用 ep2），`YumeDiskSCSI.sys` sha256
    `4d56937ad6e9620fdb8d9e63931aed0484049f5bc62c540d649bddca0f628bcc`，
    装完按服务 `ImagePath` 核对 DriverStore 文件哈希一致。

  **结论（2026-10-16 夜：已定位并修复，本条关闭）**

  又做了两轮纯计数构建（`driver-pkg-20261016-ex2`、`-ex3`），把「谁能把这个 6 写进 SRB」
  这条路走完。`ex2` 的十一个槽统计
  `DiskHandleExecuteScsi` 的四个结构检查、未知 `SrbFunction` default、CDB default、
  `DiskStartIo` 的非 `STORAGE_REQUEST_BLOCK` 分支、`DiskQueueReadSrb` / `DiskQueueWriteSrb`
  失败与两处 CDB 解析失败——一轮 357 条 Event 11 的窗口里**全为 0**（对照 `AckSeen` 非 0，
  机制是活的）。同一时间把 Event 11 正文解到字节级，确认那笔 SRB 是 DiskSpd 的
  4 KiB READ(10)（LBA ≈ 58.8 MiB，落在 `-c64M` 文件内），并核了 `srb.h`：
  `STORAGE_REQUEST_BLOCK` 与经典 `SCSI_REQUEST_BLOCK` 的 `Function` 都在偏移 2
  （storport 崩溃点 `RaidUnitCompleteRequest+0xf2` 判的就是这个字节）。**所以这个 6 不是我们写的。**

  `ex3` 换判据，不再找「谁写了 6」，改量完成行为。八个槽统计 `DiskStartIo` 入口数、
  `Σ(Function+1)`、`DiskCompleteScsiSrb` 调用数、其中 `SrbStatus != SRB_STATUS_PENDING` 的次数、
  映射为 6 的次数、读/写排队返回 `STATUS_PENDING` 的次数，外加 `AckSeen` 作对照。
  一次 4K 随机读 Q32 短用例（`-c64M -d4 -W1 -C0 -Sh -L -t1 -b4K -r -o32`）后读到：
  `StartIoCalls=162404`、`StartIoFuncSum=6658564`（= 162404 × 41，即每次入口都是 `0x28+1`，
  没有经典 SRB）、`QueueReadPending=160239`、`QueueWritePending=145`、
  `CompleteScsiSrbCalls=160384`、**`CompleteScsiSrbNotPending=385`**、`CompleteScsiSrbInvalid=0`。

  两件事同时成立：`160239 + 145 = 160384`，**每笔排队请求恰好完成一次**，没有重复的
  `DiskCompleteScsiSrb`；而 **385 次完成时 SRB 已经不是 PENDING 了**。

  根因在这里：`DiskHandleScsiCdb` 把 `*SrbStatus = SRB_STATUS_PENDING` 写在
  `DiskQueueReadSrb` **返回之后**（`scsi/scsi.c`，读、写各一处）。而 `DiskQueueReadSrb`
  在函数体里就把 SRB 挂上 `PendingReads`，紧接着还同步跑 `DiskDrainReadSlots` 发槽
  （`queue/read/read.c:331`、`341`）——SRB 已经对完成路径可见，`SrbStatus` 还是
  `DiskHandleExecuteScsi` 开头写的 `SRB_STATUS_SUCCESS`（1）。此时应用侧 ack 赶到，
  `DiskCompleteReadRequest` → `DiskCompleteScsiSrb` 就会带着一个「看起来已是终态」的 SRB 走完
  `StorPortNotification(RequestComplete)`，而 `DiskStartIo` 还在栈上。回到
  `DiskHandleExecuteScsi` 再读 `SrbStatus`，两种交错都错：

  - ack 落在 scsi.c 那次赋值**之前**：计数 +1（就是那 385 次），随后 scsi.c 又把 `SrbStatus`
    写回 0，`DiskHandleExecuteScsi` 看到 PENDING 就不完成——SRB 被我们完成过一次、却仍被当成挂起，
    队列里已经没有它，**永久泄漏**，直到 storport 自己超时。
  - ack 落在那次赋值**之后**、`DiskHandleExecuteScsi` 的判断之前：`DiskHandleExecuteScsi`
    看到非 PENDING，再调一次 `StorPortNotification(RequestComplete)`——**重复完成**，
    也是两次蓝屏的来源。

  **两次蓝屏的取证**：两份 `MEMORY.DMP`（`kd` 解，符号缓存在本机）都停在
  `storport!RaidUnitCompleteRequest+0xf2  cmp byte ptr [rcx+2], 28h`——storport 在判断手上
  这笔 SRB 是不是 `STORAGE_REQUEST_BLOCK`。两次的 `rcx` 都不是有效 SRB：一次是 `0`
  （故障地址 `2`，`0xD1`），一次是 `0xFFFFFFFFFFFFFFFD`（故障地址 `0xFFFFFFFFFFFFFFFF`，`0x1E`）。
  两个值都是「从已被回收、已被复用的内存里读出来的指针」的样子。`RaidUnitCompleteRequest`
  由 storport 自己的 DPC 调用、指针取自它自己的队列，所以只能解释为同一笔 SRB 被登记了两次完成。
  这个 `0` 与 `DiskCompleteScsiSrb` 的形态吻合：它先调 `DiskGetScsiCdbExData`，
  而那个函数（`core/protocol.c:17`）对 `Srb == NULL` 返回 `NULL` 而不是崩，所以一条 NULL SRB
  会穿过我们的代码，直到 `StorPortNotification(RequestComplete, …)` 才交到 storport 手上。
  `0xFFFF…FD` 那个值过不了这几步 SRB 字段读，只能归到 storport 的 DPC 取到了已复用的指针，
  属于推断而非已验证的链路。

  修法照抄同一份代码里 IOCTL 路径的既有写法（`control/control.c:467`：先标 PENDING，
  再调排队函数，返回 `STATUS_PENDING` 就直接 `return TRUE`）：**先把 SRB 标成 PENDING 再入队**，
  并让 `DiskHandleScsiCdb` 改返回 `BOOLEAN`（TRUE = 队列接管了这笔，调用方不得完成），
  `DiskHandleExecuteScsi` 只按这个返回值决定是否 `StorPortNotification`，**不再回读 `SrbStatus`**
  （那个字段在 SRB 入队后随时可能被完成路径改写）。改动只落在 `scsi/scsi.h`、`scsi/scsi.c`、
  `adapter/adapter.c` 三处。

  验证（同一台 VM、同一个短用例、同一次开机周期）：

  | 构建 | I/Os | IOPS | AvgLat | LatStdDev | 窗口内 Event 11 |
  | --- | --- | --- | --- | --- | --- |
  | 修复前（ex2，判别构建） | 151947 | 37898.04 | 0.101 ms | 0.100 | 357 |
  | 修复前（ex3，完成行为计数） | 153455 | 38329.31 | 0.164 ms | 0.598 | 223 |
  | 修复后（ex4，带计数器） | 163838 | 40869.72 | 0.084 ms | 0.090 | **0** |
  | 修复后（ex5，计数器已撤） | 170501 | 42581.54 | 0.085 ms | 0.118 | **0** |

  ex5 跑完后自开机起的 Event 11 总数停在 683 不动（ex3 那一轮贡献了 223）。即
  `disk` 提供程序的控制器错误归零，同时 4K 随机读 Q32T1 从 38329.31 提到 42581.54 IOPS
  （+11%）、延迟尾部从 0.598 ms 收到 0.118 ms——那 0.24% 被重复完成/泄漏的 SRB 之前是靠
  存储栈重试才没被 DiskSpd 的 `total:` 行看见的，现在这笔账消掉了。

  修复后把这几轮的诊断计数器全部撤掉（`defs.h` 的声明、`debug.c` 的打包、以及
  `adapter.c` / `scsi.c` / `protocol.c` / `read.c` / `lifecycle.c` 里的自增；`debug.c` 直接
  回到 HEAD，那一版本来就没有 PathProbe 赋值）。这一步是必须的：那四个探针字段在诊断构建里
  被计数器顶掉，留着会挡住 §3 条目 1 第四步的配槽来源与拆分计时。**条目 1 第四步因此解封。**
  本条的产包顺序：`driver-pkg-20261016-ex2`（判别构建，`YumeDiskSCSI.sys` sha256 `7b1874e2cbe6a1fb…`）、
  `-ex3`（完成行为计数，`0d86837bbd71c3fe5fa6a1e6d3749005119b9269b9d95dea7ea2562f72326b40`）、
  `-ex4`（修复 + 计数器，`ddc94ee80dbdd6072d034e25555e5a0b472f00c13aadecd774a71cd2a51c2faf`）、
  `-ex5`（修复 + 撤计数器 = **当前装机版本**，`d999090cd400fd00b964e186840e5d71c306dbae6b9fb68e0749c51d93a001a1`），
  KMDF 三包都沿用 ep2。用例输出在 `Z:\share\perf-20261016\`：`p3-ex2-short.txt`、`p3-ex4-short.txt`、
  `p3-ex5-short.txt`（ex3 那次只从控制台读，没有单独存档）。

  **本条关闭，但蓝屏只做到「机制上不再成立」，没有做到「实测不再出现」**：蓝屏是低频事件，
  `ex4` / `ex5` 各 4 秒、约 17 万笔读，能证明重复完成这条路（`CompleteScsiSrbNotPending` 385 → 0）
  没了，证明不了蓝屏率降到 0。要让越界完成不再以蓝屏收场，还需要：
  给 `PYUME_READ_PARENT_REQUEST` 和 `YUME_READ_REQUEST` 加归属签名与完成标志，
  `DiskCompleteReadRequest` 拒绝第二次完成并计数。现在这两处都没有签名，
  一笔请求被完成两次时 `parent` 会被提前 `DiskFree`，下一次仍然是 storport 拿到非法 SRB 指针。
  这一条移到 §3 条目 5。
5. 让越界的请求完成变成可记录的拒绝，而不是蓝屏（**已完成**，2026-10-17）。`PYUME_READ_PARENT_REQUEST` / `YUME_READ_REQUEST` / `YUME_WRITE_REQUEST` 各带归属签名与完成标志，两个完成函数先校验签名、再用 `InterlockedExchange` 抢完成标志，通过才动 `OutstandingFragmentCount` / `AckedCount` 并走 `DiskCompleteScsiSrb`，失败只计数返回。四个计数在 `AKPROBE path` 上是 `reject_read=` / `dup_read=` / `reject_write=` / `dup_write=`。共享头改了结构 ⇒ `YUMEDISK_COMPONENT_VERSION_BE` 升到 `1.1.3`，顺带把控制端点例程的 `NTSTATUS` 参数改成 `LONG`（`WIN32_LEAN_AND_MEAN` 下用户态没有这个 typedef）。验证：约 78.6 万次槽提交、45 万笔读、17.8 万笔写下四个计数全为 0，今天无新增 Event 11，三处 SHA-256 一致。实现与数据见 [`docs/progress/2026-10-17.md`](../progress/2026-10-17.md)。和条目 4 一样，蓝屏是低频事件，这里只证明校验没误伤合法路径、也没抓到越界；四个计数继续留在后续每轮压测里读。
6. 评估 `AppKernel` 侧写槽缓冲的归属，判断能否让 `stage_write_locked` 不再复制（**已完成**，2026-10-17）。
   - 拷贝链的第一笔账（2026-10-17 条目 2 之后）：每笔 1 MiB 写有三次 1 MiB 级别的拷贝——驱动把 SRB 数据拷进写槽、AppKernel 写 worker 把写槽拷进 staging、提交线程把 staging 拷进媒体。提交那一次实测 115 µs（1M Q1）/ 213–225 µs（1M Q8，单条 signal 线程、2200–2360 笔/秒时约占一半时间）；另两次是同一类 memcpy（读侧同类驱动拷贝为 123 µs）。1M Q1 写 990 MiB/s ≈ 1.01 ms/笔，Q8 2.27–2.36 GiB/s，说明这三次拷贝之外的往返仍有约 0.4–0.5 ms。**写吞吐不随队列深度上升不再由锁解释**。诊断开关实测每笔 1 MiB 拷贝约 0.85–1.08 ms CPU（基线 2.69 ms/笔、7 个 pass，`no-commit-copy` 1.84 ms、5 pass，`no-stage-data` 0.76 ms、3 pass），staging 的 `to_vec()` 最贵；队列深度扫描 o1/o2/o4/o8 为 483.92 / 995.88 / 1097.88 / 1123.34 MiB/s，确认存在 0.5–0.9 ms/笔的串行化资源。
   - **做法**：写槽缓冲改由主机分配并持有池（`acquire_write_slot_buffer` / `release_write_slot_buffer`），`stage_write` 成功时吞下槽缓冲直接成为 staging 记录并回传替换缓冲，拒绝时缓冲留在 AppKernel；`StagedFragment` 只记 `payload_offset` / `payload_length`，提交与 overlay 读都取 `payload()`；正常路径缓冲由池复用，每笔不再分配。顺带删掉每次投递的 1 MiB `memset`（驱动会写满它拿到的 header 与 payload）。
   - **结果**：相邻窗口 A/B（depth=8/workers=4/read_split=1M）1M Q8 写旧构建 737.69 MiB/s / 6.650 ms / CPU 3.35 ms/笔，新构建 1841.90 / 1.507 ms / 0.85 ms/笔，最终构建 1831.70 / 1.577 ms / 0.845 ms/笔——吞吐 ×2.50、延迟 ×4.4、CPU/笔 ×3.9。4K Q32 写 3039.31 → 7291.43 IOPS（CPU/笔 577 → 236 µs），4K Q32 读 35513.63 → 41530.20 IOPS；4K 混合在噪声内（同构建本会话内 6393–11746 IOPS），CPU 更低。四计数全 0，`disk` Event 11 自 2026-10-17 起为 0，三处 SHA-256 一致，26 项单测全过。实现与原始数据见 [`docs/progress/2026-10-17.md`](../progress/2026-10-17.md) 的「条目 6」一节，输出在 `Z:\share\perf-20261017\item20-slot-buffer-ownership.txt`。
   - **下一步**：剩下的一次大拷贝是提交把 staging 拷进媒体（单条 signal 线程，1M Q8 下 213–225 µs/笔）。按原计划评估「提交与 staging 合并」，代价是拒绝写时的回滚副本；或者把提交也做成缓冲所有权转移（媒体直接把 staging 缓冲当作提交来源之外的另一条路），需要先在 §2.2 量清提交线程还能剩多少时间。
   - **更新（2026-10-18 凌晨）**：上述「合并」已验证不成立，两条加速拷贝的尝试也都被真实路径否掉，见 [`docs/progress/2026-10-17.md`](../progress/2026-10-17.md) 的「条目 6 续」一节。微基准里 `rep movsb` 与 AVX2 非时态存储分别比 `memcpy` 快 1.9× 和 3×，但在真实 1M Q8 写上相对紧邻基线每次都更慢（−10%～−25%）；说明当前限制项不是提交拷贝的带宽。媒体是一整块平坦 `Vec<u8>`，读路径的 `source_ptr` 会把其中一段直接借给驱动，所以提交这次拷贝无法在不破坏跨块零拷贝读的前提下消除。本条关闭；后续改从每笔提交的外围成本和协议往返入手。
7. 给写路径的 staging 积压设上限，消掉「1M Q32 写卡死 + 进程内存 12 GB」（**已完成**，2026-10-17 23:00–23:50）。
   - 现象：item20 的构建在 `-c256M -d20 -W2 -C0 -Su -L -t4 -b1M -o8 -w100`（depth=32/workers=4）下只有 1070.15 MiB/s / 25.126 ms，运行中 `AKWPROBE` 停在 `pending_writes=32 posted_slots=0`，结束后 `AKLOOP` 读到 `staged=0 pool=10731 rust_live=11787 MiB`；进程私有内存 12.8 GB，系统提交 21.9/22.8 GiB，`query=0xC000009A`。
   - 根因：提交只在唯一 signal 线程上做（`copy_us=493–2324`，`take_lock_us`/`restore_lock_us` 均为 0～5，`util=99.7%`），写侧却没有任何上限；每个 staged 片段占一个完整 1 MiB 槽缓冲，峰值积压≈池里多出来的缓冲，提交回收后全部留在池里不收缩。内存压力再反噬拷贝速度，形成正反馈直到分配失败。
   - 修法：`DiskRuntime` 增加 `StagingBacklog { pending, limit, Condvar }`，`limit = clamp(queue_depth × 4, 64, 256)`；`host_stage_write` 拿运行锁前等 `pending < limit`（3 s 上限），提交回收时减计数并唤醒。`slot_buffers` 池上限 64，超出直接释放。
   - 结果：同一用例 1751.36 / 1775.13 / 1896.30 MiB/s（旧 1070.15），延迟 17.9 / 17.4 / 16.1 ms（旧 25.126），进程私有内存 1.16 GB（旧 12.8 GB）；`staged` 峰值约 136、`pool=64`、`wait_timeout=0`、`commit_fail=0`；4K Q8 写 11399.75 IOPS、4K Q32 读 39775.57 IOPS；四计数全 0，SHA-256 与 Event 11 检查通过。探针撤掉后的最终构建 `rust-cli-backpressure-final.exe`（`1f664905…2983`）复测 1686.46 MiB/s / 18.331 ms，私有内存 1156.8 MiB。实现与原始数据见 [`docs/progress/2026-10-17.md`](../progress/2026-10-17.md) 的「条目 7」一节，输出在 `Z:\share\perf-20261017\item21-write-backlog.txt`。
   - 第二轮（提交唤醒）：临时 `AKCSTAT` 分段计时显示提交里拷贝占 80–90%，其余主要是回收缓冲时的 `notify_all` 惊群（回收 1 个片段唤醒全部背压等待者，实测约 120 µs/事件）。改成按回收片段数 `notify_one` 后，非拷贝开销降到 20–50 µs；单变量 A/B 2430.03 → 4157.90 MiB/s、10.726 → 6.816 ms，三轮 4157.90 / 2713.01 / 4401.88；同窗口交错对照（各两次）2585.23/2651.68 → 3174.36/3080.72 MiB/s、12.058/11.634 → 7.021/6.293 ms（+20% 吞吐、−43% 延迟）。最终构建（`rust-cli-notifyone-final.exe` `6c97f767…56d3`）三轮 2735.44 / 2677.03 / 3051.81 MiB/s、6.70 / 7.62 / 7.45 ms，4K Q8 写 12131.68 IOPS / 2.256 ms、4K Q32 读 43216.25 IOPS / 2.484 ms；私有内存 1.21 GB，四计数全 0，SHA-256 与 Event 11 检查通过。
   - **下一步**：非拷贝开销已经压到 20–50 µs，剩余的大头是「staging → 媒体」的 163–279 µs 拷贝（纯 memcpy 基准 156 µs/1 MiB 热缓冲）。并行 memcpy 在 VM 上负优化，不并行化提交；「提交与 staging 合并」与两种更快的拷贝方式（`rep movsb`、AVX2 非时态存储）已在条目 6 续里被真实路径否掉——更快的拷贝反而更慢，说明提交拷贝的带宽不是当前限制项。无论哪种，都依赖本条的积压上限，否则会回到内存爆炸。
   - 第三轮（提交线程）：临时 `AKSIG` 探针确认 signal 线程在 1M Q8 写下 97.1–99.6% 忙、每响应约 280 µs，且 `commits≈responses`——忙的就是提交拷贝本身。把提交改到唯一专用线程（signal 线程只投递 `(runtime, event_id)`）后，signal 线程降到 0.3–0.5%，提交线程 92.6–99.8% 忙、约 2900–3950 次/s、每次 270–290 µs；纯写/纯读不变（A3/B3 纯读相等），4K 4 线程 50/50 混合三对相邻对照都小幅变好（+0.5%～+3.8%，含一对反序）。最终构建 `rust-cli-committhread-final.exe`（`03c5a735…c1c1`）三轮 1M 4923.68 / 4908.36 / 4947.30 MiB/s、6.365 / 6.374 / 6.314 ms；4K Q8 写 15038.86 IOPS / 0.418 ms、4K Q32 读 41247.26 IOPS / 0.539 ms；混合 7355.74 IOPS / 17.366 ms；私有内存 1157.2 MiB，四计数全 0，SHA-256 与 Event 11 检查通过。实现见 [`docs/progress/2026-10-17.md`](../progress/2026-10-17.md)「条目 7 续」，数据在 `Z:\share\perf-20261017\item23-commit-thread.txt`。
   - **下一步（结论）**：调度层面已经到底——单线程、每 MiB 约 280 µs 的媒体拷贝就是天花板，signal 线程忙不忙并不影响吞吐。再往下只有「让媒体写入本身更快」（存储介质、写合并、减少每笔 1 MiB 的拷贝次数）这一类改动；继续调线程/唤醒不会再有收益。若还有未被解释的延迟，应转去量上游协议往返和写 worker 的排队，而不是提交路径。
8. 消掉写 ack 批的同步代理往返（**已完成**，2026-10-18）。照条目 7 结论里「转去量上游协议往返」那一步，写 path 探针把每笔写的固定成本拆到 4K Q8 上的 `issue_us≈158`、`apply_us≈38`；issue 与批大小无关，刷写线程约 91% 忙，是 4K Q8/Q32 写不随深度上升的直接候选。
   - 做法：给 `YumeDiskCommandWriteAckBatch` 增加直接控制端点。小型端口 `DiskSubmitControlCommand` 在提交者栈上直接调 `DiskHandleWriteAckBatchIoctl`，KMDF 新增 `ControlSubmitSyncMessage` 与 `ControlHandleWriteAckBatch`，`EvtIoDeviceControl` 增加会话占用与正文校验。协议版本不变。
   - 结果：`issue_us` 158.33/158.65 → 40.91/34.07，`path ack_us` 72.68 → 20.08/35.51，刷写线程占用约 91% → 约 36%。DiskSpd 4K Q1 写 +62%、1M Q1 写 +34%、1M Q8 写 +23%，4K Q8 写持平；4K Q32 写离散大（同构建 14.6k / 14.6k / 10.7k）不下结论。
   - **下一层**：4K Q8/Q32 写现在由上游 SRB 提交/完成与写 worker 排队限制（§2.4），不是 ack 刷写线程；再往下的候选是把 `AckBatchMaxRanges` 的实际批攒起来（当前 wake 太勤，`avgranges≈1.2`），或在写 worker 侧降低每笔的 `post+drain`（本次探针 4K 写约 66 µs/笔）。实现、构建身份与原始数据见 [`docs/progress/2026-10-18.md`](../progress/2026-10-18.md) 和 `Z:\share\perf-20261018\note-wackdirect.txt`。
   - ack 攒批与多刷写线程都被单变量实验否掉：人为等 100 µs 让 `avgranges` 1.34 → 2.87，但 `issue_us` 涨到 143 µs/批、每笔成本不变，4K Q8 写 11,642（更差）；4 条刷写线程共享队列只有 8,861 IOPS（−27%），驱动侧 ack/完成在 `WriteQueueLock` 与 StorPort 上互斥。两条都已回滚。
   - **写 worker 的 `post` 已降下来（混合槽，§2.5）**：每 worker 四分之一槽全尺寸、其余 64 KiB，驱动按「能装下这一片的最小槽」选，拆分粒度取最大槽 payload。单笔 `post_us` 31.4 → 23.5（−25%），4K Q8 写 +19%、Q32 写 +15%、1M Q8 写持平、读组不变。**4K 写的下一层回到每笔的 `drain`（探针 4K 写约 35 µs/笔，其中 `stage_write` 约 17 µs）与上游 SRB 提交/完成。** 实现、构建身份与原始数据见 [`docs/progress/2026-10-18.md`](../progress/2026-10-18.md) 和 `Z:\share\perf-20261018\note-mixslot.txt`。
   - **下一层的一次性收尾（2026-10-18）**：4K 写归因为 CPU0 上的单核固定成本（约 99%，其中约 88% 内核），刷写线程钉核更差；drain 的批量等待与「中块高深度被 24 个大槽卡住」两个候选都被单变量实验否掉（Q32 实际在途只有 2–3.5 笔）。详见 §2.6。
   - **写批协议（2026-10-19）**：把每槽一次投递改成每批一次 `WRITE_BATCH`，4K Q32 写 18,672 → 56,640～61,924 IOPS、Q8 18,870 → 24,701～26,387；Q1 与之持平（5,201 对 5,295），1M Q8 略低（3,805 对 4,477 MiB/s）。每批往返约 520 µs，Q1 的四次串行跳转仍是架构下限。设计、四个修复、AIMD 与轮转填批见 §2.8，完整数据见 [`docs/progress/2026-10-19.md`](../progress/2026-10-19.md)。
   - **写 ack 合并进 WriteBatch（2026-10-19，§2.9）**：ack 跟着下一批的正文一起下发，独立 ack 命令从热路径消失（`wack batches=0`）。4K 写 Q32 69,060 → 72,399、Q1 5,522 → 5,776、1M Q8 3,870 → 4,144 MiB/s；「2 worker × 16 槽」的批几何 A/B 全面低于 4 × 8，已回退。
   - **写路径直连媒体（2026-10-19，§2.10）**：ack 带「源地址/媒体地址」，微端口结算时把槽载荷直接拷进媒体，应用侧 staging 与提交线程从写路径消失（`stage_calls=0`）。1M Q8 4,144 → 5,442 MiB/s（三次均值 5,367，+29.5%），4K Q8 27,553 → 28,472，Q1 与 Q32 在历史区间内。
9. 读批在驱动队列见底时提前完成（**已完成**，2026-10-19）。应用刚投递的读批填完所有排队读、而队列里再没有等待发槽的读时，驱动直接把这一副批完成，不等应用的冲刷窗口。结果写进 `EventCount` 的 `FLAG_IDLE` 位，应用据此跳过批大小收缩；同时把写批的选批顺序改成先填已经动过的批。4K 读 4,793 / 24,320 / 54,936 → 6,754 / 35,971 / 77,779 IOPS，写行在历史区间内。每 worker 四副批与 Q1 自旋等待两项单变量实验都被实测否掉并已回退。设计、探针与原始数据见 §2.11 和 [`docs/progress/2026-10-19.md`](../progress/2026-10-19.md) §8，输出在 `Z:\share\perf-20261019-idlecomp\`。

10. 客户端介质补齐直写钩子（**已完成**，2026-10-19）。用户报告客户端建的盘 SEQ1M Q8T1 写只有约 3 GB/s。定位为 `tauri-client` 的 `DenseMemoryMedia` 缺少 `source_ptr` / `target_ptr`，`BackendRust` 退回 staging 与单线程提交；同驱动 A/B 无钩子 2,591 MiB/s、有钩子 5,642–5,767 MiB/s，客户端补钩子后回到 4,740 / 5,435 MiB/s。`SparseMemoryMedia` 跨页不连续，当时保持回退；§2.13 已补页内直连。细节见 §2.12 与 [`docs/progress/2026-10-19.md`](../progress/2026-10-19.md) §9。

11. 客户端与 rust-cli 的 BackendRust/AppKernel 契约对齐（**已完成**，2026-10-19）。逐项对照两边的调用面，接口集合与语义等价；差异集中在介质与构建配置，已按 rust-cli 对齐：`NetworkMedia`（缓存默认参数、50 ms 脏块扫描、诊断观测点）、`SparseMemoryMedia` 页内直连、`network_core` 测试特性归入 dev-dependencies、网络盘 `read_split_bytes=0`。客户端专属语义保留。`cargo test --release --lib` 112 passed，本地 denseMem 数据面未改。细节见 §2.13 与 [`docs/progress/2026-10-19.md`](../progress/2026-10-19.md) §10。

## 4. 实现细节

### 4.1 Q8 并发读的等待来源（已定案）

2026-10-16 用 per-worker 计数和 Q1/Q8/Q32 三点把原来的候选逐条判掉：

- 槽分布不均：**不成立**。12 个读 worker 各自服务 ≈95670 笔读（ep2 整轮 session），驱动侧那条全局 `PostedReadSlots` FIFO 把每个新到的 SRB 交给队头槽，天然按 worker 轮转。
- 读 worker 单轮工作量：**曾经是重点**。合并前 Q1T1 时每笔读的投槽 29 µs、收割 16 µs、派发 ack 154 µs，三者相加 199 µs，与 2.2 里 `rust-cli` 那 198 µs/笔吻合，也就是应用线程的时间几乎全花在派发 ack 上。合并命令把派发 ack 并进投递之后，应用线程每笔是投递 72.4 µs 加收割 36.7 µs；ep2 之后是投递 66 µs 加收割 37 µs（`issue_us≈6.35e6` / `drain_us≈3.5e6` 除以每 worker 的 ≈95670 笔），而 worker 有约 92% 的时间在等（§2.2）。
- 每槽一次 work item 加每槽一次 `IoAllocateIrp`：**已经删掉**。合并命令那一轮把这两项列为 §3 条目 1 第三步的目标（work item 跳转实测 15.02 µs（Q32）/ 18.79 µs（Q1）串在关键路径上，`IoAllocateIrp` 只有 0.22 µs）；ep2 用直接控制端点把两者一起去掉，`SubmitQueueTicks` / `IrpPrepTicks` 现在恒为 0，见 §2.2。
- `AK_DISK_SLOT_ENGINE_POLL_MS` 的 15.625 ms 量子：**不成立**。槽在启动时就预投满，稳态读不等这个量子。
- `AkProtocolAsyncIoBegin` 上有没有第 3 次拷贝：**不成立**。读槽事件和载荷在同一块缓冲里，一笔读只搬两次，第二次在小型端口。

定案：Q8 以上的延迟增长原来是 4 个 vCPU 被 362 µs/笔的固定成本压满后的排队，斜率与「队列深度 × 边际 CPU ÷ 4」吻合。合并命令那一轮把每笔固定 CPU 降到 188 µs、Q32T1 的 CPU 占用降到 78.5%；ep2 之后 4K 随机读 Q32T1 延迟 0.131 ms、Q1T1 延迟 0.119 ms，两者已经持平，这条排队增长在实测里不再出现。每笔仍付的固定动作见 §2.2，下一步按 §3 条目 1 第五步摊销。

ack 那条路的处置：应用侧 154 µs 的派发里，绝大部分是 KMDF 在应用线程里同步代理到小型端口的那一次往返。合并命令把 ack 和投槽放进同一条命令，往返只剩一次；ep2 又把它后面那次 work item 跳转删掉，小型端口在提交者栈上先把上一笔读结算掉再挂槽，这次往返实测 45.14 µs（§2.2），深度 1 的收益见 §2 的 Q1T1。

### 4.3 第五步的设计与实际落地（§3 条目 1 第五步）

第五步的落脚点不是「批处理框架」，是把按笔付的两次交接（45.14 µs 的提交往返、37.99 µs 的配槽与完成回投）摊到一批上。计划里写的是「一个挂起的 `WAIT_READ` + 一条同步批量 `READ_ACK_BATCH`」，实现时并成了一条命令，理由是两条命令会付两次提交往返和一次完成回投，而合并命令快就快在「结算上一批 + 挂回本批」在同一次调用里（§4.2）。实际落地：

- 命令 `YumeDiskCommandReadBatch`(32)。正文 `{AckCount, SlotCount}` + `AckCount` 条 `YUMEDISK_READ_BATCH_ACK {EventId, PayloadOffset, IoStatus, DataLength}`；输出缓冲固定为 `[RESULT(16)][SlotCount × EVENT(32)][载荷区]`，事件 `i` 写在 `RESULT` 之后第 `i` 个事件位，应用侧的槽下标与事件下标一一对应。
- 驱动先结算上一批的 ack（把 `KernelVa + PayloadOffset` 处的载荷拷进 SRB、完成 SRB），再在 `ReadQueueLock` 内把本批挂到 `PostedReadBatches` 尾部、`PostedReadSlotCount += SlotCount`，最后一次 `DiskCompleteSlot` 完成整批 owner。逐条 ack 失败只累计失败数、不影响其余条；`AckCount == 0 && SlotCount == 0` 是冲刷命令，把该 target 上所有 `NextSlot > 0` 的未满批立即完成。
- 批大小 `N = ceil(QueueDepth / ReadWorkerCount)`，`mem`/`file` 新增 `depth=`、`workers=`（默认 96/12 不变）。`YUMEDISK_READ_BATCH_RESULT.Reserved0` 改成 `PendingReadCount`（布局仍 16 字节），驱动在批完成时报告当时还在排队、没配上槽的读数，应用只在它非零时才 `AkDiskGrowReadBatchSlots`；收缩由冲刷带回的 `EventCount` 驱动，连续三次攒不满才缩到 `max(1, EventCount)`。
- 取消按批的 `TxId` 处理；`DiskCompleteSlot` / `DiskNotifyDirectSlot` 接收 `const YUME_SLOT_OWNER*`，批次与写槽走同一个完成出口。逐槽的 `POST_READ_SLOT`(20)、`READ_ACK_SLOT`(29)、`READ_ACK`(22) 及其三处栈一起删掉，不留两套。`YUMEDISK_COMPONENT_VERSION_BE` 升到 1.2.0。
- 两个并发不变量是修过两次蓝屏换来的：冲刷时**逐节点**摘表（不能把表头当节点 `InsertTailList` 到临时表）；「这一格是否填满了本批」必须在 `ReadQueueLock` 内用局部 `BOOLEAN batchFull` 定案、锁外只看局部值（否则两个 worker 取同一批最后两格时会双双完成、把批释放两次）。

**实测（2026-10-17 14:00–14:40，干净环境）**：4K 随机读 depth=32/workers=4 的 Q32T1 为 100627.72 IOPS / 393.08 MiB/s / 0.195 ms，`avgbatch=7.95 maxbatch=8`，`call_driver_us=66.01`（/8 ≈ 8.3 µs/笔）、`completion_us=24.06`（/8 ≈ 3.0 µs/笔），四个拒绝/重复计数全 0。摊销成立，Q32T1 判据满足。

**没兑现的部分与回改**：Q1T1（depth=1 6324.05、默认 96/12 5325.54、96/1 6045.97）低于 1.1.4 的 8326.59；1M 顺序读 Q1T1 1494.61、Q8T1 4019.97 MiB/s，低于 2844.54～2956.40 / 6580.89～6783.44（同窗口 `Y:` 只有历史值的 0.67～0.73，折算后差距缩小但仍存在）。结构原因在计划里没预见到：**一个 worker 只有一个挂起批，已投出的槽数必然等于实际并发**。批一满，这些槽随 owner 完成而消失，应用要跑完 `read_bytes` 拷贝和下一次提交才补回来；这段时间设备侧有效队列深度下降。1M 每批的应用侧成本实测 `issue_us` 444 µs + `drain_us` 345 µs（批 1.56 笔），正好对上回退幅度。Q1 下批退化为 1，提交往返重新回到关键路径。旋转填批让批大小收敛到 `并发 / (worker 数 × 上下文数)`，缩批之后槽池没有余量，所以这不是调参能解决的。

回改方向（§3 条目 1 第六步，**已实施并收敛，2026-10-17**）：先试了每 worker 两份挂起批上下文（一份收事件、一份当槽池余量），启动时都投出去，完成一份立刻结算并补投；填批不是纯 FIFO，而是**按 worker 分组轮转、组内表头优先**：纯 FIFO 下两份上下文交错挂在同一个表里，读仍会被摊到两份上（实测 `avgbatch=4.99`、Q32 57–80k）；分组后同一 worker 只有表头那份收读（`avgbatch=7.99`）。随后做了单变量实验（只把上下文数从 2 改回 1）：Q32/Q8/Q1 都没有差别，`rt_avg_us` 反而从 85.2 降到 37.5，只有 1M Q8 少 9%。**因此最终配置是「每 worker 一份上下文 + 分组填批」**，源码树与装机版都停在这一版；稀释由分组解决，槽池余量这条假设不成立。三个验收点仍未达到，下一步见 §3 条目 1「下一步」。



### 4.2 读槽缓冲的别名窗口（合并命令后按构造关闭）

合并前载荷住在槽自己的 `ReadDataBuffer` 上，应用在投出 `READ_ACK` 之前就把槽放回待投状态，槽被重新投递后驱动可以把下一笔读挂上，而应用再跑一次 `AkDiskCopyReadData` 就往同一块缓冲写，与在途 `READ_ACK` 的拷贝抢同一块内存。

合并命令按构造关掉了这个窗口：一个槽被配上一笔读时就从 `PostedReadSlots` 摘掉，应用把载荷准备好之后，才在「结算这笔读 + 挂回槽」的同一条命令里把它交出去；小型端口在同一个调用里先 `RtlCopyMemory` 再完成 SRB、再把槽挂回队列。也就是说载荷的写入、驱动的拷贝和挂槽首尾相接，槽在载荷被驱走之前不会接受下一笔读。驱动写这块缓冲的另一处只有 32 字节的读事件（`YUMEDISK_READ_SLOT_EVENT`，`queue/slot/slot.c:95`），落在载荷区之前，且只在挂槽时写，此时应用不碰这块缓冲。改动这一块时保持「载荷在槽自己的缓冲里、交付和挂槽同一次调用」这两条不变量。

**已实施（2026-10-17，第七步的下一步）的扩展改掉了第一条不变量**：ack 现在可以直接指向媒体内存（denseMem 的 `Vec<u8>`，进程内地址稳定、只读），驱动在提交者线程的上下文里从媒体 VA 拷进 `Srb->DataBuffer`，应用不再先拷进批缓冲。保持的约束因此变成「媒体内存在这笔 ack 被结算之前不变」，由两件事保证：`BackendRust` 每交出一个媒体指针就记一个租约，`commit_disk_runtime_staging` 在写锁内等租约归零才写（拿不到就拒绝这次提交）；denseMem 的 `Vec` 只在创建时定容、之后原地写，不搬移。**staging 覆盖层命中这笔读的区间时必须继续走拷贝**（覆盖层内容随写入变化，不能把地址交出去），`Media::source_ptr` 在这条路上返回 `NOT_SUPPORTED`。别名窗口仍然关闭：载荷的源在结算与拷贝的同一次调用里被消费，应用之后的写不会碰到它（媒体缓冲是插入写，不走读路径）。唯一不再被锁保护的是 CLI 的 `dbg-write` / 共享内存直写这类带外写，它们本来就不与 I/O 路径互斥，现在撕裂窗口从一次 `memcpy` 缩短到一笔读的提交往返。

## 5. 问题约束

- 只测内存盘。文件盘和网络盘的数字受介质本身支配，混进同一张表会掩盖链路问题。
- DiskSpd 只操作挂载后的文件，不直接对物理盘号下发 I/O。
- 每次替换 `rust-cli` 都要重新初始化并格式化 `X:`，因为 denseMem 盘完全驻留内存，进程退出后内容不保留。基线和修复版都走这一步，两边条件对称。
- 初始化、分区和格式化 `X:` 必须在管理员会话里执行（`Initialize-Disk` / `New-Partition` / `Format-Volume -Partition`）。普通会话下这三步会静默失败，磁盘停在 RAW，且不会返回可在输出里看到的中断。
- `vm_win11` 是 8 个逻辑处理器（`Win32_ComputerSystem.NumberOfLogicalProcessors=8`，2026-10-17 核对；本节和 §1 早期写的 4 vCPU 有误，按 4 推出的「188 µs × 4 = 21277 IOPS」那条线要按 8 重算成 42554）。并发测试时不要把压测进程和其他工作叠在一起跑。
- 本机 `cargo` 会输出 `error deleting lock file for incremental compilation session directory (os error 5)`，这是 Windows 文件锁噪声，用 `--message-format=short` 可确认源码侧零警告。
- Q1T1 的顺序 1M 读曾经不论内存代数、不论 CPU 主频都是 60 MB/s，因为瓶颈是 15.625 ms 时钟量子，不是计算。后续遇到与该特征一致的常数，先查等待，再查拷贝。
- 同一个 `rust-cli` 二进制跨次运行的读吞吐有约 ±12% 波动，写吞吐波动明显更小。判断读路径是否退化前，先在同一次开机内跑一次同二进制基线，不要拿上一次开机的数字对照。
- 合并命令那一轮在深度 1 上付过一次线程跳转的代价：4K 随机读 Q1T1 比合并前慢约 13%、1M 顺序读 Q1T1 慢约 12%，队列深度 2 以上转为收益。ep2 把这次跳转删掉之后 Q1T1 是 8326.59 IOPS，高于 base 臂的 3238.70。读路径的改动都按 Q1T1（深度 1）和 Q32T1（吞吐）两个点一起量，只看其中一个会判反。
- 批量读那一轮（2026-10-17，`READ_BATCH`）的同一个坑换了个形状：批越大 Q32 越赚（100k IOPS），但批退化为 1 时提交往返重新回到关键路径，Q1T1 只有 5325～6324；而且「已投出的槽数 = 实际并发」让 1M 读的有效深度在应用拷贝期间掉下来。**只要读路径改成「一批一次交接」，就必须同时量 Q1T1、Q32T1 和 1M Q1/Q8 三组**，并且看 `avgbatch` 确认批有没有真的攒起来；只看 Q32 会把 Q1/1M 的回退放过去。同窗口的 `Y:` 对照不能省：本轮的 `Y:` 只有历史值的 0.67～0.73，跨窗口直接比会误判成代码问题。
- 小型端口的控制调用在目标 SRB 被完成之前不返回（`DiskHandleIoControlSrb` 对 slot 类命令返回 `SRB_STATUS_PENDING`）。ep2 之前这条等价于「每投一个槽挂住一个系统 worker 线程」，「session 持有长期 worker 批量 drain 队列」那条候选因此不可行；ep2 之后提交命令在提交者栈上直接调小型端口，没有可以配对的读时以 `STATUS_PENDING` 返回且不挂住任何线程，批量化的障碍只剩正文长度（§4.3）。
- 换驱动用 `devtidy install|uninstall|purge --package-root <本地路径>`，不需要重启系统：提示「需要重启」只说明有进程占着设备句柄（通常是 `rust-cli`），结束那个进程再装即可当场换代码。`devtidy` 不接受 UNC 路径（`\\vmware-host\...` 会被改写成 `C:\vmware-host\...`），先把包复制到 VM 的本地路径再装。
- 装完核对身份用服务 `ImagePath` 指向的 `C:\Windows\System32\DriverStore\FileRepository\...` 文件的 SHA-256，不要用安装包目录里的哈希。

## 6. 开发原则

本节对应 [`docs/development/development-principles.md`](../development/development-principles.md)，按本 TODO 的内存盘链路场景展开；worker 循环每轮的单步或批量语义、退出语义和队列消费由 [`docs/development/runtime-structure.md`](../development/runtime-structure.md) 约束。

### 6.1 极简核心原则

- 一次只改一条推进链：读槽投递、`READ_ACK` 回刷、媒体锁范围、写槽缓冲归属各自单独改、单独测，不合并成一次大改。
- 先量后改。每个改动都要指到具体的计数器或延迟数字（`AppKernel` 的读槽/读 ack 计数、驱动的 debug 计数、DiskSpd 的 `total:` 行），不接受只看代码观感。
- 只解决已经测出来的瓶颈。当前不需要第二种 slot 传输实现、不需要新的批处理框架、不需要按盘类型分支的重试策略。
- 新增结构前先问能不能靠删旧结构解决：能删拷贝就不加缓冲池，能删跳转就不加线程。

### 6.2 激进更新原则和删除优先原则

- 驱动侧读路径把「每笔一次合并命令加一次完成回投」替换成「每读 worker 一条挂起的 `READ_BATCH`（上一批 ack + 本批槽）」（§3 条目 1 第五步、§4.3），旧的逐槽命令 `POST_READ_SLOT` / `READ_ACK_SLOT` / `READ_ACK` 和挂挂起槽的记账一起删掉，不留两套（已完成，2026-10-17）。第六步在这个结构上只加分组填批（`GroupId` + `LastReadGroup`，组间轮转、组内表头优先）与「多余的挂起批」的机制，不引入第二套传输路径（已完成，2026-10-17）；机制支持多份上下文，单变量实验后最终配置定在一份（见 §4.3）。写槽的预投路径继续走异步 slot 路径，这几轮都不动。
- 已经完成的 P0 修复（SRB 传输上限、响应循环事件驱动、`StagingStore` 提交去克隆）不保留旧行为的兼容分支和回退开关。
- 数清每笔 1M 写的拷贝链之后再动 `stage_write_locked`：能靠改 `AppKernel` 侧写槽缓冲归属删掉的拷贝，不靠 Rust 侧再加一层缓存承接。

### 6.3 单一来源原则

- 一笔读是否完成的判定只有一处：驱动 `DiskCompleteReadRequest` 的 `OutstandingFragmentCount`（`read.c:138`）。用户态不另行推算 fragment 是否齐。
- 槽的归属只有一处：驱动的 `PostedReadSlots` 列表。不新增一张「槽属于哪个 worker」的映射表来纠正分布，要改分布就改投递或取用规则本身。
- 媒体内容只有一处：denseMem 的 `RwLock<Vec<u8>>`。staging 只持有未提交的写，不复制媒体内容。
- 结论数字只有一处：DiskSpd 的 `total:` 行。不另算一份「内部平均延迟」当结论。

### 6.4 边界检查原则

- `queue_depth` 与 worker 数的组合上限继续只在 `AkDiskValidateParams`（`AppKernel/src/disk/state/state.c:199`）校验，按 `MAXIMUM_WAIT_OBJECTS` 拒绝越界组合。
- `SectorSize`、`ReadSplitBytes`、`DataLength` 的约束在 `AkDiskCreate` 和 `DiskFindAdapter` 入口确定，核心搬运路径不再逐笔判断。
- 驱动侧 slot 描述符的合法组合（`Capacity` 与 slot 类型、`KernelVa` 非零、`EventId` 非零）只在 `DiskHandleSubmitSlotIoctl`、`DiskHandleReadAckIoctl`，以及 KMDF 的 `ControlHandleReadAckSlot`（合并命令入口，`Slot.KernelVa` 和 `PayloadVa` 由内核填，应用侧必须留零）校验一次，下游按成立处理。

### 6.5 结构重构与层次依赖原则

- 目标是把一笔 1 MiB 读压到只受拷贝次数和往返次数限制。动结构之前先分清哪些拷贝和往返是协议必需的（应用缓冲 → SRB 那一笔属于小型端口职责），哪些是结构自找的。
- 改动放在正确的层：数据搬运和 SRB 完成留在小型端口，请求编排和 ack 派发留在 `AppKernel`，媒体读写和暂存在 `BackendRust`。不把上一层的职责下移或上提来绕过问题。
- 单文件接近 1000 行、职责混杂或同类逻辑散落时按最小子组件目录拆，`YumeDiskSCSI/queue/read`、`queue/slot` 已是这个形态，新增代码继续按目录承接，不平铺 `read_xxx.c`。
- 共享锁内不做外部 I/O、阻塞等待和潜在重入回调。读侧的驱动调用只有两处：挂起的 `WAIT_READ`（异步，应用线程只负责等），和正文短的同步 `READ_ACK_BATCH`（§4.3）。`WAIT_READ` 的等待在调用之外，不在任何共享锁里；直接端点不再承载「等一笔读完成」这种长阻塞（`READ_ACK_BATCH` 的正文长度由批大小封顶）。写槽预投继续走异步 slot 路径（`ControlProxySlotSubmitAsync`）。

### 6.6 测试覆盖原则

- 每改一条推进链，同步补该窗口的测试：并发读的 fragment 完成判定、合并命令下槽的复用（结算前不能被配上下一笔读）、`StagingStore` 提交失败回滚。
- 保持 `windows/BackendRust` 的 `cargo test` 全绿，新窗口用边界用例承接，删掉失效用例。
- 数据完整性每轮都做三处 SHA-256 比对（写入源、盘上直读、`robocopy /J` 回读），并确认 `command_failures`、`protocol_failures`、`responses_dropped`、`session_notices_dropped` 全为零。

### 6.7 文档跟随实现原则

- `docs/development/runtime-structure.md` 第 8 节的基线随读 worker、写 worker、响应循环的语义变化同步改写，不留旧语义。
- 每轮改动落 `docs/progress/YYYY-MM-DD.md`，写清条件、二进制 SHA-256 和结论；本 TODO 的 §2、§3、§4 随实际进展收敛，做完的项删掉，不保留历史版本。

### 6.8 语言风格原则

- 沿用项目已有术语：slot、SRB、session、target、staging、`READ_BATCH`、`WRITE_BATCH`。
- 进度和 TODO 的表述落到执行者、动作、对象和可观察结果，例如「驱动侧每投一个 slot 调一次 `IoQueueWorkItem`」，不写「slot 提交路径存在开销」。
- 禁止词表见 [`docs/rules/documentation-rules.md`](../rules/documentation-rules.md)。「在飞」改写成「处理中的 X」「未完成的 X」；「钉住」这类词改写成「确定下来」「证实」「固定」等具体说法。

## 7. 测试和联调说明

- 测试机：`vm_win11`（Windows 11，AMD Ryzen 7 5800H，8 个逻辑处理器，10 GiB 内存），驱动 `YumeDiskKMDF` 与 `YumeDiskSCSI` 已安装并运行。
- 系统蓝屏或重装驱动之后重启了虚拟机：等 1 分钟让 MCP 自启恢复（8013 普通权限走 HKCU `Run`，8014 管理员权限走登录计划任务）。恢复了就继续手上的工作；1 分钟还没恢复就停下来等手动恢复，不要持续重试。虚拟机是自动登录的，登录会话由系统自己建立，不需要在控制台人工登录。
- 运行壳：桌面 `rust-cli`，用 `mem size=1024` 建 denseMem 盘，在管理员会话里初始化并格式化 NTFS 后挂 `X:`。
- 压测命令：`C:\Users\0\Desktop\DiskSpd\amd64\diskspd.exe -c256M -d15 -W5 -C0 -Sh -L -t1`，顺序组用 `-b1M -si`、随机组用 `-b4K -r`，队列深度用 `-o1`、`-o8` 和 `-o32`，写组加 `-w100`。目标文件固定为 `<盘>:\ds-<tag>.dat`。
- 批量读（1.2.0 起）要按被测队列深度建盘：`mem size=1024 depth=<Diskspd -o> workers=<n> target=0`。**2026-10-18 复核（更正）**：`read_split=0` 在 SCSI 驱动里是「不拆 SRB」（`splitBytes = DataLength`），不是 512 字节步长；AppKernel 的载荷步长会在拷贝前按事件长度放大，所以 4K 读不会被碎片化。此前「0→512 步长导致 4K 读只有 8.0k」的结论作废：那 8.0k 是跑完整套 profile 后的状态，新建盘第一轮默认参数就能到 30k；`read_split=4096` 的「提升」发生在新建盘后的第一次测量，且会让 1M 读被拆成 256 个事件（SEQ1M Q1 读 91 MiB/s）。`read_split` 只影响大于该值的 SRB，4K 及以下不要设。真正的变量是读批几何：默认 `96/12` 在 Q32 上每批只有 2.4 笔（`rt_avg_us` 808），`96/4` 是 8 笔（180），`32/4` 是 8 笔（47，4K Q32 读 59–64k IOPS）。2026-10-18 已把默认读 worker 改成 4、起始批 `min(ceil(depth/workers), 8)`、回升要求排队读 ≥ 本批槽数（见进度文档「读批几何形状与 offered depth」）。**depth/workers 改了就一定得 `rm target=0` 重建盘、重新初始化/格式化、重写测试文件**；Q1 组可以额外测 `depth=1 workers=1` 与默认两个点。
- 压测中途不要 kill diskspd：会把队列弄脏，同一会话的读吞吐掉下来且不自行恢复，只能重建盘。整轮跑完再取下一个用例。
- 一次会话混跑久了读平台会从 30.8k 掉到 21k（§2.3），`rm target=0` + `mem size=1024` + 重新格式化恢复。判断代码回退之前先看是不是这个状态。
- **每组测量前先跑一组 4K Q32T1 确认在量级上**（1.2.0 批量读构建约 100k，1.1.4 及更早约 30k），不在就先找原因、不记数；同一开机内顺带跑一组 `Y:` 对照，用它的漂移系数折算跨窗口比较。2026-10-17 11:28–11:50 出现过整机层面的掉速：4K Q32 读只有 13～15k，而且**原基线二进制（`AD008E25…` + `8994C0FF…` + `C46506F8…`）同样只有 14905、`C:`（VMware NVMe，不经过我们的驱动）只有 Q1 8343 / Q8 13120 / Q32 13289、1M 随机读 Q4 只有 1640.63 MiB/s**，`Y:` 仍是 170k；同期 DiskSpd 自己报的总 CPU 约 78%（健康时 32%），客机 11:28 重启、12:00 前后未做任何改动自行恢复。最可能是重启后的客机后台负载（更新扫描/Defender/索引）挤掉完成线程，未取到直接证据。**那一段的所有数字都不与 11:00 的矩阵比，也不进文档**（本轮已丢弃一批）。判断顺序：先换基线二进制复测 → 再拿 `C:` 对照 → 两者同样低就停手等环境恢复，不要去改代码。
- 已知缺陷（2026-10-17 报，已修）：`rm target=<id>` 之后 `exit`，下一个 `rust-cli` 进程打开会话失败（`open session failed, status=0xC0000001, win32=259`），`pnputil /restart-device ROOT\SCSIADAPTER\0000` 之后恢复。根因在关闭路径：`AkClose` 的 `RemoveAllDisks`（close flag）先把微端口的 `CurrentSessionId` 清零，随后 KMDF 文件清理发 `DetachControl`（仍带已关闭的会话号），而 `DiskClaimSessionLocked` 当时只为 `QueryScsiInfo` 放行，`DetachControl` 便把空槽重新认领成旧号且不再清；下一个会话的 `AttachControl` 带新号 → `STATUS_SHARING_VIOLATION`，设备打开失败，只有重启适配器能复位。`54dc5142` 让 `QueryScsiInfo` / `AttachControl` / `DetachControl` 都不参与认领，并让 attach 显式接管新会话号，缺陷已消。2026-10-18 在含该提交的构建（SCSI `7d6c74a8…`）上复核 4 次会话切换全部正常。
- 每组取 DiskSpd 文本输出的 `total:` 行，**MiB/s 和 IOPS 两项都记**，与该组的主量纲无关：过去 1M 组只记 MiB/s、4K 组只记 IOPS，两个量纲不能直接比，回算要靠块大小（4 KiB 下 MiB/s = IOPS ÷ 256，256 KiB 下 MiB/s = IOPS ÷ 4，1 MiB 下两者数值相等）。平均延迟和延迟标准差一并记。落盘的 `diskspd.csv` 每行给 `用例, 基线 IOPS, 基线 MiB/s, 当前 IOPS, 当前 MiB/s, 倍数`；进度文档和本 TODO 引用某一组数字时同样给两项，只留了单项的旧数字回算后标注来源。
- 同一轮里 `X:` 和 `Y:`（ImDisk 内存盘）跑同一组参数，两个目标放同一个开机周期，不拿上一次开机的数字对照。`Y:` 是手工建的 ImDisk RAM 盘，不是系统自带；2026-10-18 下午它已不在（`Get-Disk` 只剩系统盘和 YumeDisk），`ImDskSvc` 启动也不会自动重建。没有 `Y:` 时改用同会话读组做窗口判据：重建盘后先跑 4K Q1/Q8 读，和上一轮同构建的数字比，漂移在 ±15% 内才继续记写组；不要直接拿跨窗口的绝对数相减。
- 中块（64 KiB–1 MiB）顺序写组比 4K 组更容易受窗口影响：同一构建、同一用例可以相差 12% 以上（2026-10-18 的 256K Q32：1,734.82 → 1,937.49 MiB/s，中间只隔一次重建盘）。这类组只接受同窗口内的交错或连续 A/B，并带上读判据；跨窗口的差值不要当成容量或代码结论。判断「是否被队列深度卡住」先用 DiskSpd 的 `AvgLat` 回算实际在途笔数（`IOPS × AvgLat`），offered depth 不等于 in-flight depth。
- 每轮替换驱动后，用服务 `ImagePath` 指向的 `C:\Windows\System32\DriverStore\FileRepository\...` 文件核对 SHA-256（§5），再重建并格式化 `X:`，再跑测试。不需要重启：设备管理器要是提示重启，说明还有进程占着设备句柄，先结束它（MCP 自己占用的话用 `terminal_*` 关掉那个会话里跑的程序，不要杀 runner）。
- `devtidy install --package-root <路径>` 只把包装进 DriverStore、**不重绑设备**（报 `device_kept`，服务 `ImagePath` 仍指旧目录）。要真正切到新包用 `pnputil /add-driver <inf> /install`（SCSI、KMDF 各一次，管理员会话），它会给出新的 `oemNN.inf` 并报 `installed on device`。该版本没有 `/update-driver`。要回退到更旧的包得先 `pnputil /delete-driver <oemNN.inf> /uninstall /force` 把较新的包删掉，设备才会落回旧包。
- 内核驱动服务不能用 `Get-CimInstance Win32_Service` 查（会查不到），读 `HKLM:\SYSTEM\CurrentControlSet\Services\<name>\ImagePath`；`ImagePath` 形如 `\SystemRoot\System32\DriverStore\...`，核对哈希前把 `\SystemRoot\` 换成 `C:\Windows\`。
- 压测文件要用 DiskSpd 自己写（`-c256M -w100 -d4 -Sh`）或真实的非零内容。`fsutil file createnew` 建出来的文件 valid data length 为 0，NTFS 直接把 4K 读按零填充完成、根本不落到盘上——实测同一组参数会给出 391581 IOPS / 0.002 ms 的假数字。
- 驱动侧探针从 `AKPROBE path ...` 行读，测量字段与不能相减的原因见 §2.2；失败原因和配槽来源从同一行的 `raw=` 段读（§3 条目 1 第四步、条目 4）。批量读的批有没有真的攒起来看每个读 worker 的 `AKPROBE read ...` 行：`slots=`（该 worker 的批容量）、`batches=`、`avgbatch=`、`maxbatch=`；批退化时 `avgbatch` 会贴近 1，此时 Q32 再高也不说明批在起作用。`rt_avg_us` 含槽空等时间，Q1 下会被拉长到毫秒级，不能当延迟用，延迟以 DiskSpd 的 `total:` 行为准。
- 事件日志用 `Get-WinEvent -FilterHashtable @{LogName='System'; ProviderName='disk'}` 取。Event 11 的 CDB 在 `[xml]$e.ToXml()` 的 `<EventData><Binary>` 里解（`$e.Binary` 是空的），`28 00 <LBA> 00 00 08 00` 是 4 KiB 的 READ(10)。
- `AppKernel` 由 `windows/BackendRust/build.rs` 通过 `cc` 编进 `rust-cli`，所以它的改动和 Rust 侧改动一起构建、一起替换；需要单独归因时，临时回退其中一个改动，分别构建两个二进制，在同一次开机内各跑一遍。
- 构建 `rust-cli` 要在 MSVC 环境里跑，否则 `cc` 起的 `cl.exe` 找不到 `windows.h`（报 `C1083`）：先 `call "C:\opt\MicrosoftVisualStudio\2026\Community\VC\Auxiliary\Build\vcvars64.bat"`，再 `cargo build --release`（在 `windows/rust-cli` 下），产物 `windows/rust-cli/target/release/rust-cli.exe`，VM 上的位置是 `C:\Users\0\Desktop\rust-cli.exe`。
- 数据完整性：每轮改完读写路径后写 32 MiB 和 7777777 字节两种长度的随机内容，比对写入源、盘上直读和 `robocopy /J` 无缓冲回读三处 SHA-256，并读 `stats` 和 `query` 确认 `command_failures`、`protocol_failures`、`responses_dropped`、`session_notices_dropped` 全为 0。
- 结果落到 `vm_win11` 的 `Z:\share\perf-YYYYMMDD\`，本机从 `C:\Users\Zightch\Desktop\VM\win11\share\` 读取。
- 收尾时删除 `X:` 上的测试文件，`rm target=all` 后退出 `rust-cli`，关闭自己开的终端会话。不清理 `storer`、`gateway`、fault proxy、协议模拟器和 MCP runner。
