# 文件盘 mmap 与页直接交付（2026-11-24）

> 历史验证记录：本文记录当时构建的测量结果与结论，正文中的 `Media::read_locked` / `write_locked`、`DiskSessionAtIo`、`AtIo` 等是当时接口或内部名称；当前公共接口为 `ByteIo` 的 `read_at`、`write_at`、`fill_range`、`flush`（见 [ByteIO SDK 与绑定](../public/byteio-sdk.md)），本文正文保持当时记录，未按新名称回写或重新测量。


> 版本说明：本文第 2 节的吞吐数据是在「视图直接拷贝、未按请求锁页」的版本上测出来的。当前可写文件盘实现每笔 SRB 会先 `IoAllocateMdl` + `MmProbeAndLockPages` 再拷贝，用于把缺页失败收敛成单笔 SRB 的 `STATUS_IO_DEVICE_ERROR`，不让内核异常逃出 worker 线程；吞吐需要按当前代码重测。
>
> 只读路径版本注记（2026-12-02）：本文第 1、4、5 节关于只读文件盘 `source_ptr` / 映射页直读的结论，只适用于本次修复前的构建。当前 `RawFileMedia::open` 对只读盘不创建映射，`media_section_handle()` 与 `source_ptr()` 都返回 `None`；读走 `READ_BATCH` 的宿主复制路径（`AkDiskCopyReadData` -> `read_bytes` -> `read_locked` 文件句柄），ack 不提供 `PayloadVa`，由 `PayloadOffset` 指回本批 payload 缓冲。改动原因是驱动结算 ack 时直接 `RtlCopyMemory`，没有按 SRB 锁页和异常处理，冷页调入失败无法归属到当前 SRB；改走文件句柄后，底层 I/O 错误可以作为该 SRB 的失败状态返回。下文只读 IOPS 数字仍是修复前构建的实测值，未按当前路径重测。

`RawFileMedia` 以前只走 `read_locked` / `write_locked`，每次 I/O 都要经过
AppKernel 批处理和文件句柄读写。本轮把文件映射成 section，交给 SCSI 微端口的
`MediaSection` 直接映射；当时文件盘的读 SRB 和写 ack 可以完全绕过 AppKernel
的载荷拷贝。只读路径后来改回宿主复制，见文首注记。

## 1. 实现

- `RawFileMedia` 自己的 `FileMapping`：用 `CreateFileMappingW` 把已打开的 RAW
  文件建成 file-backed section，宿主侧 `MapViewOfFile` 得到同一组页。
- `RawFileMedia` 增加 `mapping: Option<FileMapping>`：
  - `read_locked` / `write_locked` 在有映射时直接 memcpy 映射视图；
  - `source_ptr` / `target_ptr` 对可写盘返回映射地址，写路径由微端口直接拷到文件页；
  - `media_section_handle` 对可写盘把 section 交给 `YUMEDISK_CREATE_DISK.MediaSection`；
  - `adopt_pending` 和 `Drop` 调用 `FlushViewOfFile` + `File::sync_all`，保证
    直接写和 mmap 写最终落盘。
- `SharedMemory` 已从 `BackendRust` 和项目里移除；`DenseMemoryMedia` 改为持有自己的
  `Vec<u8>`，`sm` / `smid` / 共享内存注册表也一并删除。文件盘的 section 完全由
  `RawFileMedia` 创建和维护。
- **统一按需拷贝**：所有暴露 `MediaSection` 的介质都只做
  `MmMapViewInSystemSpace`，视图保持 pageable，不再 `MmProbeAndLockPages` 整段锁页；
  每笔读写在 PASSIVE_LEVEL media worker 里先按该 SRB 的范围 `IoAllocateMdl` +
  `MmProbeAndLockPages`，`RtlCopyMemory` 之后 `MmUnlockPages` + `IoFreeMdl`。建盘不会
  page-in 整个镜像，9 GiB 文件也能走页直连。dense 盘不暴露 section，只持有自有内存，
  其 source/target 走 ack 指针，本身没有锁页路径。
- **只读文件不共享 section（修复前实现）**：当时 `media_section_handle()` 对只读盘返回
  `None`，section 只由宿主自己持有；读仍用 `source_ptr`，由 AppKernel 在 ack 里给出
  映射页地址，写被 SCSI 只读标志拒绝。当前只读路径已不建映射、`source_ptr` 返回
  `None`，见文首只读路径版本注记。

## 2. 实测（视图直接拷贝版本，未按请求锁页）

下表对应「视图直接拷贝、未按请求锁页」的版本；当前可写文件盘实现每笔 SRB 多做一次 MDL 分配和锁页/解锁。

640 MiB RAW 文件盘，512 MiB 测试文件，DiskSpd 2.3.0，`-d8 -W2 -Su -L -t1`，
每个用例 2 轮：

| 用例 | locked 路径（第 13 节基线） | mmap + 页直接交付 |
| --- | ---: | ---: |
| 4K Q1 读 IOPS | 4.6k–5.0k | 55.4k / 59.7k |
| 4K Q32 读 IOPS | 4.4k–5.7k | 60.1k / 52.3k |
| 4K Q1 写 IOPS | 约 5.2k | 52.1k / 54.6k |
| 4K Q32 写 IOPS | 约 5.3k | 53.5k / 52.4k |
| 1M Q1 读 MB/s | 约 0.8k | 6873 |
| 1M Q8 读 MB/s | 约 0.8k | 6294 |
| 1M Q1 写 MB/s | 约 0.6k | 10060 |
| 1M Q8 写 MB/s | 约 0.7k | 6902 |

4K 随机读写从约 5k 提升到 **52k–60k IOPS**；1M 顺序读写从约 0.8 GB/s
提升到 **6.3–10 GB/s**。

SharedMemory 移除后，dense 盘不再共享 section，只保留自有内存和 source/target
指针：同一台 VM 上 4K Q32 读约 20.6k IOPS、写约 7.9k IOPS，低于旧 section
直连的 60k，但不再需要跨进程 section。

## 3. 数据完整性

在 640 MiB 盘上写入 `persist.bin`（64 MiB，末段 64 字节非零），记录
SHA-256：

`1214D9CDEEE54711B491A2BD3F00777B4B93491B2DDA313CAA2EB2B511099754`

退出 rust-cli（触发 `RawFileMedia::Drop` 的 `FlushViewOfFile` + `sync_all`），
重新用同一镜像建盘后再读，哈希一致，说明直接写和 mmap 写都能落盘。

## 4. 边界

- **所有对齐大小（可写文件盘）**：section 都交给微端口，但微端口不整段锁页，而是由
  PASSIVE_LEVEL media worker 按 SRB 锁页拷贝。建盘不会 page-in 整个文件，
  随机读写仍走页直连。
- **只读文件（修复前构建）**：`source_ptr` 可用，`target_ptr` 为 `None`；不会误写。
  当前只读盘 `source_ptr` 也返回 `None`，见文首只读路径版本注记。
- **非扇区对齐的文件长度**：只有 `actual_size == aligned_size` 才建 mapping；
  否则保留原来的零填充尾部语义和文件句柄路径。
- **写回时机**：直接写落在 file cache 的脏页里，`Drop`/`adopt_pending` 时
  flush；不是每条 SRB 都 `FlushFileBuffers`。这和 mmap 的常规语义一致，
  但如果要求每笔写立即落盘，需要另外加 write-through 策略。

## 5. 大文件与只读补充（同一版本，未按请求锁页）

- 9 GiB 文件盘（pageable media worker）：创建不再卡住；4K Q32 读约 71.1k
  IOPS、写约 73.2k IOPS，1M Q8 读约 7.64 GB/s。
- 640 MiB 文件盘在统一策略后 4K Q32 读约 57.2k IOPS、写约 70.4k IOPS，
  与原先整段锁页的小文件路径同量级。
- 640 MiB 只读文件盘（修复前构建）：不共享 section，`source_ptr` 仍可让 AppKernel 把
  ack 直接指向映射页；4K Q32 读约 19k IOPS，写被 SCSI 只读标志拒绝。该数字未按当前
  只读复制路径重测，见文首只读路径版本注记。
