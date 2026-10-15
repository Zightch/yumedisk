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

上一轮 `tauri-client` 网络盘恢复模型 TODO 已归档到 `docs/tmp/archive/2026-10-15-tauri-network-disk-recovery-model/`，归档文档只用于追溯，不再作为本轮实现和测试依据。

## 1. 目标要求

- 内存盘在 `vm_win11` 的 DiskSpd 文件测试中，1M 顺序读、1M 顺序写、4K 随机读、4K 随机写四组在 Q1T1 和 Q8T1 下都随队列深度上升。
- 单请求平均延迟与队列深度无关。当前 1M 顺序读 Q1T1 已是 1.921 ms，Q8T1 却升到 13.572 ms，这表示并发下仍存在整批请求共付的等待。
- 每笔 1M 写的数据拷贝次数降到 2 次以内。当前是 4 次，其中 2 次是 `StagingStore` 为保存副本做的分配加拷贝。
- 应用停止响应时，读路径和写路径都能在有限时间内退出，不依赖额外的隐式事件。

## 2. 当前现状

1M 顺序读 Q1T1 已经从 61.91 MiB/s 提到 519.30 MiB/s，4K 随机读 Q1T1 从 61.97 IOPS 提到 3565.20 IOPS，两处的时钟量子等待已经移除。完整对照表见 [`docs/progress/2026-10-15.md`](../progress/2026-10-15.md) 的「内存盘链路读延迟修复（P0）」。

剩余的等待和拷贝集中在四层，按 2026-10-15 的实测和代码走查结果列出：

- `windows/AppKernel/src/disk/ak_disk.c` 读 worker：`AkDiskDrainCompletedReadPlane` 每轮用 `WaitForMultipleObjects` 等 `AK_DISK_SLOT_ENGINE_POLL_MS`（10 ms，无 `timeBeginPeriod` 时按 15.625 ms 返回）。Q8T1 下平均延迟 13.572 ms、标准差 3.389 ms，说明多数请求仍等满一个量子；4K 随机读 Q8T1 的标准差 17.216 ms，存在偶发长停顿。
- `windows/BackendRust/src/staging.rs`：`stage_write_locked` 用 `data_buffer.to_vec()` 复制一份写槽数据，`commit_locked` 用 `self.writes.get(&event_id).cloned()` 再整体克隆一次，`overlay_read_locked` 每次读都构造 `Vec` 并 `sort`。两处克隆都是整块堆分配加置零。
- `windows/BackendRust/src/runtime.rs`：`host_read_bytes` 取 `read()`，`host_stage_write` 取 `write()`，`run_signal_loop` 的提交也取 `write()`，三者共用 per-disk 的 `RwLock<DiskRuntime>`。`run_signal_loop` 每轮只处理一个响应和一个 notice，两个队列都空时 `Sleep(EVENT_WAIT_POLL_MS)`（100 ms）。
- `windows/YumeDiskKMDF/.../transport/runtime.c`：每投一个 slot 调一次 `IoQueueWorkItem(..., DelayedWorkQueue, ...)`；`transport/transport.c` 每投一个 slot 调一次 `IoAllocateIrp`，request、IOCTL buffer 和 work item 都已复用，IRP 没有复用。

## 3. 工作内容

1. 定位并消除 Q8 并发读残留的整批等待：先量单个 probe read 在 Q1 和 Q8 下的延迟差，确认等待落在哪一层，再改。
2. 去掉 `StagingStore` 的两处整块克隆：`stage_write_locked` 与 `commit_locked` 改为转移所有权，`overlay_read_locked` 加空 store 直接返回。
3. 缩短 `RwLock<DiskRuntime>` 的独占持有时间，让数据面读写不再和媒体提交在同一把锁上互等。
4. 把媒体提交从 100 ms 轮询的响应循环里拿出来，并给响应队列一个唤醒事件。
5. 驱动侧把 slot 提交改成 session 持有的长期 worker 批量 drain，并把 IRP 纳入已有的对象池。
6. `AkDiskValidateParams` 补 `queue_depth` 和 `read_worker_count` 的组合上限校验。
7. 按 `docs/development/runtime-structure.md` 第 8 节同步每一条改动过的循环语义。

## 4. 实现细节

### 4.1 Q8 并发读的等待来源

候选位置按先验概率排列：

- `windows/AppKernel/src/disk/ak_disk.c` 读 worker：worker 数量为 12，每 worker 8 个读槽。Q8T1 只有 8 个请求在飞，可能落在同一 worker 上，也可能是 8 个 worker 各一个。同一 worker 内 drain 会批量收割，不同 worker 各自独立等待。
- `windows/AppKernel/src/protocol/ak_protocol.c` 的 `AkProtocolAsyncIoBegin`：`AkDiskBeginReadAckAsync` 把读槽的 `ReadDataBuffer` 作为 `DeviceIoControl` 的输出缓冲传给 `IOCTL_YUMEDISK_APP_COMMAND`，长度是当时的 `DataLength`。需要确认驱动从哪个方向搬运这 1 MiB，以及这是否在每笔读上多付一次内核拷贝。
- `windows/shared/yumedisk_proto.h` 与驱动读路径：确认 `READ_ACK` 的数据是在调用线程内同步搬完，还是挂到 work item 上。

### 4.2 已知的读槽缓冲别名边界

`AkDiskDispatchPendingReadAcks` 把 `ack_context->DataBuffer` 指向 `slot_context->ReadDataBuffer`，然后 `AkDiskResetReadSlotPendingState` 释放该读槽供下次投递。正常路径下驱动先完成 `READ_ACK` 再交付下一个读请求，`AkDiskDrainCompletedReadPlane` 也先查 ack 再查 slot，所以不会读到被覆盖的缓冲。当 `AkDiskHandleReadAckCompletion` 走可恢复错误分支时，`HasPayload` 和 `DataBuffer` 都保留，而读槽已经可以被新完成覆盖。改动这一块时要一并处理，不额外扩大暴露。

## 5. 问题约束

- 只测内存盘。文件盘和网络盘的数字受介质本身支配，混进同一张表会掩盖链路问题。
- DiskSpd 只操作挂载后的文件，不直接对物理盘号下发 I/O。物理盘号路径需要额外权限，命令行参数也不一致。
- 每次替换 `rust-cli` 都要重新初始化并格式化 `X:`，因为 denseMem 盘完全驻留内存，进程退出后内容不保留。基线和修复版都走这一步，两边条件对称。
- `vm_win11` 只有 4 个 vCPU。并发测试时不要把压测进程和其他工作叠在一起跑。
- 本机 `cargo` 会输出 `error deleting lock file for incremental compilation session directory (os error 5)`，这是 Windows 文件锁噪声，用 `--message-format=short` 可确认源码侧零警告。
- Q1T1 的顺序 1M 读曾经不论内存代数、不论 CPU 主频都是 60 MB/s，因为瓶颈是 15.625 ms 时钟量子，不是计算。后续遇到与该特征一致的常数，先查等待，再查拷贝。

## 6. 开发原则

- 一次只改一条推进链，每改一条就在 `vm_win11` 上跑完整 8 组复测，保留修复前后的两个二进制和 SHA-256。
- 先量后改。每个改动都要能指到具体的计数器或延迟数字，不能只凭代码观感。
- 去掉冗余拷贝优先于新增缓冲池。新增结构前先判断能不能靠删除已有结构解决。
- 读写两条 worker 循环各自写清每轮是单步推进还是批量处理，不把两种语义混在一个循环体里靠分支临时决定。
- 文档跟随实现：`docs/development/runtime-structure.md` 第 8 节的基线随循环语义变化同步改写。

## 7. 测试和联调说明

- 测试机：`vm_win11`（Windows 11，AMD Ryzen 7 5800H，4 vCPU，10 GiB 内存），驱动 `YumeDiskKMDF` 与 `YumeDiskSCSI` 已安装并运行。
- 运行壳：桌面 `rust-cli`，用 `mem size=1024` 建 denseMem 盘，在 Windows 里初始化并格式化 NTFS 后挂 `X:`。
- 对照盘：机器上已挂载的第三方内存盘 `Y:`，1 GiB NTFS。
- 压测命令：`C:\Users\0\Desktop\DiskSpd\amd64\diskspd.exe -c256M -d15 -W5 -C0 -Sh -L -t1`，顺序组用 `-b1M`、随机组用 `-b4K -r`，队列深度用 `-o1` 和 `-o8`，写组加 `-w100`。目标文件固定为 `<盘>:\ds-<tag>.dat`。
- 每组取 DiskSpd 文本输出的 `total:` 行，记录 MiB/s、IOPS、平均延迟和延迟标准差。
- 每轮替换二进制后先用 `Get-FileHash` 核对 SHA-256，再跑测试。
- 数据完整性：每轮改完读写路径后写 32 MiB 和 7777777 字节两种长度的随机内容，比对写入源、盘上直读和 `robocopy /J` 无缓冲回读三处 SHA-256，并读 `stats` 和 `query` 确认 `command_failures`、`protocol_failures`、`responses_dropped`、`session_notices_dropped` 全为 0。
- 结果落到 `vm_win11` 的 `Z:\share\perf-YYYYMMDD\`，本机从 `C:\Users\Zightch\Desktop\VM\win11\share\` 读取。
- 收尾时删除 `X:` 和 `Y:` 上的测试文件，`rm target=all` 后退出 `rust-cli`，关闭自己开的终端会话。不清理 `storer`、`gateway`、fault proxy、协议模拟器和 MCP runner。
