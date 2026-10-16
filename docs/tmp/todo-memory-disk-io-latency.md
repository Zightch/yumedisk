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

## 1. 目标要求

- 内存盘在 `vm_win11` 的 DiskSpd 文件测试中，1M 顺序读、1M 顺序写、4K 随机读、4K 随机写四组在 Q1T1 和 Q8T1 下都随队列深度上升。
- 单请求平均延迟与队列深度无关。当前 1M 顺序读 Q1T1 是 0.559 ms，Q8T1 升到 1.832 ms，并发读仍存在整批请求共付的等待。
- 写路径的拷贝次数继续下降。`commit_locked` 的整块克隆已经去掉，`stage_write_locked` 的 `to_vec()` 还留着。
- 应用停止响应时，读路径和写路径都能在有限时间内退出，不依赖额外的隐式事件。

## 2. 当前现状

2026-10-16 的实测（三版对照表见 [`docs/progress/2026-10-16.md`](../progress/2026-10-16.md)）：

- 1M 顺序读 Q1T1 为 1783.64 MiB/s，Q8T1 为 4258.02 MiB/s。
- 1M 顺序写 Q1T1 为 1187.89 MiB/s，Q8T1 为 1698.73 MiB/s。
- 4K 随机写 Q1T1 为 2608.14 IOPS，Q8T1 为 7628.08 IOPS。
- 写延迟标准差从 15.323 ms 降到 2.682 ms，写提交不再等固定的 100 ms 轮询周期。
- 剩下的等待和拷贝集中在三层：

- `windows/AppKernel/src/disk/ak_disk.c` 读 worker：`AkDiskDrainCompletedReadPlane` 已按 `out_drained` 快速续跑，但队列深度 8 下 1M 顺序读平均延迟仍从 0.559 ms 升到 1.832 ms。`AK_DISK_SLOT_ENGINE_POLL_MS` 为 10 ms，仓库内没有任何位置调用 `timeBeginPeriod` 或 `NtSetTimerResolution`，等待按 Windows 默认 15.625 ms 时钟量子返回，所以只靠等待超时唤醒的那部分请求仍会付一个量子。
- `windows/BackendRust/src/staging.rs`：`stage_write_locked` 仍用 `data_buffer.to_vec()` 复制一份写槽数据。调用方 `AkDiskStageWriteSlot` 传进来的是 `header->Data`，指向每槽复用、下一次投槽前会 `memset` 的 `SlotBuffer`，Rust 侧必须持有自己的副本，所以这笔拷贝在当前缓冲复用关系下无法直接删除。
- `windows/BackendRust/src/runtime.rs`：`host_read_bytes` 取 `read()`，`host_stage_write` 和 `run_signal_loop` 的提交取 `write()`，三者共用 per-disk 的 `RwLock<DiskRuntime>`，媒体提交期间读请求会排队。
- `windows/YumeDiskKMDF/.../transport/runtime.c`：每投一个 slot 调一次 `IoQueueWorkItem(..., DelayedWorkQueue, ...)`；`transport/transport.c` 每投一个 slot 调一次 `IoAllocateIrp`，request、IOCTL buffer 和 work item 都已复用，IRP 没有复用。

## 3. 工作内容

1. 继续定位并消除 Q8 并发读残留的整批等待：先量单个 probe read 在 Q1 和 Q8 下的延迟差，确认等待落在哪一层，再改。
2. 缩短 `RwLock<DiskRuntime>` 的独占持有时间，让数据面读写不再和媒体提交在同一把锁上互等。候选做法是把 `media.instance` 从 `DiskRuntime` 的同一把锁里拆出去，让媒体读只和媒体写互等。
3. 驱动侧把 slot 提交改成 session 持有的长期 worker 批量 drain，并把 IRP 纳入已有的对象池。
4. 判断 `MemDiskSCSI` 与 `YumeDiskSCSI` 剩余约 2.8 倍的差距来自哪里。两者用同样的 `FILE_QUAD_ALIGNMENT` 加 `STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE` 组合，也同样不设 `MaximumTransferLength`，`MemDiskSCSI` 在 PVE Win10 上单线程顺序读记录到约 5041 MiB/s。需要在 `MemDiskSCSI` 自己的宿主上量一次适配器描述符和 `HwStartIo` 的完成方式。
5. 评估 `AppKernel` 侧写槽缓冲的归属，判断能否让 `stage_write_locked` 不再复制。这属于结构调整，改之前先把每笔 1M 写的拷贝链数清楚。

## 4. 实现细节

### 4.1 Q8 并发读的等待来源

候选位置按先验概率排列：

- `windows/AppKernel/src/disk/ak_disk.c` 读 worker：worker 数量为 12，每 worker 8 个读槽。Q8T1 只有 8 个请求未完成，可能落在同一 worker 上，也可能是 8 个 worker 各一个。同一 worker 内 drain 会批量收割，不同 worker 各自独立等待。
- `windows/AppKernel/src/disk/ak_disk.c` 的 `AK_DISK_SLOT_ENGINE_POLL_MS`：等待超时按 15.625 ms 时钟量子返回，任何依赖超时唤醒的路径都会付一个量子。先确认 Q8T1 下是否仍存在只能靠超时唤醒的轮次，再决定是调 `timeBeginPeriod` 还是继续减少等待次数。
- `windows/AppKernel/src/protocol/ak_protocol.c` 的 `AkProtocolAsyncIoBegin`：`AkDiskBeginReadAckAsync` 把读槽的 `ReadDataBuffer` 作为 `DeviceIoControl` 的输出缓冲传给 `IOCTL_YUMEDISK_APP_COMMAND`，长度是当时的 `DataLength`。需要确认驱动从哪个方向搬运这 1 MiB，以及这是否在每笔读上多付一次内核拷贝。

### 4.2 已知的读槽缓冲别名条件

`AkDiskDispatchPendingReadAcks` 把 `ack_context->DataBuffer` 指向 `slot_context->ReadDataBuffer`，然后 `AkDiskResetReadSlotPendingState` 释放该读槽供下次投递。正常路径下驱动先完成 `READ_ACK` 再交付下一个读请求，`AkDiskDrainCompletedReadPlane` 也先查 ack 再查 slot，所以不会读到被覆盖的缓冲。当 `AkDiskHandleReadAckCompletion` 走可恢复错误分支时，`HasPayload` 和 `DataBuffer` 都保留，而读槽已经可以被新完成覆盖。改动这一块时一并处理这个分支。

## 5. 问题约束

- 只测内存盘。文件盘和网络盘的数字受介质本身支配，混进同一张表会掩盖链路问题。
- DiskSpd 只操作挂载后的文件，不直接对物理盘号下发 I/O。
- 每次替换 `rust-cli` 都要重新初始化并格式化 `X:`，因为 denseMem 盘完全驻留内存，进程退出后内容不保留。基线和修复版都走这一步，两边条件对称。
- 初始化、分区和格式化 `X:` 必须在管理员会话里执行（`Initialize-Disk` / `New-Partition` / `Format-Volume -Partition`）。普通会话下这三步会静默失败，磁盘停在 RAW，且不会返回可在输出里看到的中断。
- `vm_win11` 只有 4 个 vCPU。并发测试时不要把压测进程和其他工作叠在一起跑。
- 本机 `cargo` 会输出 `error deleting lock file for incremental compilation session directory (os error 5)`，这是 Windows 文件锁噪声，用 `--message-format=short` 可确认源码侧零警告。
- Q1T1 的顺序 1M 读曾经不论内存代数、不论 CPU 主频都是 60 MB/s，因为瓶颈是 15.625 ms 时钟量子，不是计算。后续遇到与该特征一致的常数，先查等待，再查拷贝。
- 同一个 `rust-cli` 二进制跨次运行的读吞吐有约 ±12% 波动，写吞吐波动明显更小。判断读路径是否退化前，先在同一次开机内跑一次同二进制基线，不要拿上一次开机的数字对照。

## 6. 开发原则

- 一次只改一条推进链，每改一条就在 `vm_win11` 上把 8 组全部复测一遍，保留修复前后的两个二进制和 SHA-256。
- 先量后改。每个改动都要能指到具体的计数器或延迟数字，不能只凭代码观感。
- 去掉冗余拷贝优先于新增缓冲池。新增结构前先判断能不能靠删除已有结构解决。
- 读写两条 worker 循环各自写清每轮是单步推进还是批量处理，不把两种语义混在一个循环体里靠分支临时决定。
- `AppKernel` 由 `BackendRust/build.rs` 通过 `cc` 编进 `rust-cli`，所以它的改动和 Rust 侧改动一起构建、一起替换；需要单独归因时，用临时回退其中一个改动、分别构建两个二进制测量。
- 文档跟随实现：`docs/development/runtime-structure.md` 第 8 节的基线随循环语义变化同步改写。

## 7. 测试和联调说明

- 测试机：`vm_win11`（Windows 11，AMD Ryzen 7 5800H，4 vCPU，10 GiB 内存），驱动 `YumeDiskKMDF` 与 `YumeDiskSCSI` 已安装并运行。
- 运行壳：桌面 `rust-cli`，用 `mem size=1024` 建 denseMem 盘，在管理员会话里初始化并格式化 NTFS 后挂 `X:`。
- 压测命令：`C:\Users\0\Desktop\DiskSpd\amd64\diskspd.exe -c256M -d15 -W5 -C0 -Sh -L -t1`，顺序组用 `-b1M`、随机组用 `-b4K -r`，队列深度用 `-o1` 和 `-o8`，写组加 `-w100`。目标文件固定为 `<盘>:\ds-<tag>.dat`。
- 每组取 DiskSpd 文本输出的 `total:` 行，记录 MiB/s、IOPS、平均延迟和延迟标准差。
- 每轮替换二进制后先用 `Get-FileHash` 核对 SHA-256，再跑测试。
- 数据完整性：每轮改完读写路径后写 32 MiB 和 7777777 字节两种长度的随机内容，比对写入源、盘上直读和 `robocopy /J` 无缓冲回读三处 SHA-256，并读 `stats` 和 `query` 确认 `command_failures`、`protocol_failures`、`responses_dropped`、`session_notices_dropped` 全为 0。
- 结果落到 `vm_win11` 的 `Z:\share\perf-YYYYMMDD\`，本机从 `C:\Users\Zightch\Desktop\VM\win11\share\` 读取。
- 收尾时删除 `X:` 上的测试文件，`rm target=all` 后退出 `rust-cli`，关闭自己开的终端会话。不清理 `storer`、`gateway`、fault proxy、协议模拟器和 MCP runner。
