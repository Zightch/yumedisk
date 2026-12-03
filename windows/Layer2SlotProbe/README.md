# Layer2SlotProbe

Layer 2 performance probe for the existing YumeDisk SCSI and KMDF drivers. It
does not link or load AppKernel or BackendRust.

The process owns one YumeDisk session and creates target 0 as a 1 GiB disk. It
allocates a fixed 1 GiB regular committed user-mode buffer and pre-faults its
4 KiB pages. I/O runs on the current batch protocol:

- 4 read workers, each with one `READ_BATCH` outstanding. The output buffer is
  `READ_BATCH_RESULT` + 8 `READ_SLOT_EVENT` records + a 1 MiB payload slot per
  record. A worker posts the next batch on completion, carrying the previous
  batch's acks.
- Each read ack uses `PayloadVa = backing + OffsetBytes` and leaves
  `PayloadOffset` zero, so the miniport copies the backing bytes straight into
  the SRB. `GroupId` is the worker index + 1.
- 4 write workers, each with one `WRITE_BATCH` of 8 slots outstanding.
  `SlotCapacity` is `YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + 1 MiB`. A
  completion walks `FilledCount` slots and builds one ack per filled slot with
  `YUMEDISK_WRITE_ACK_FLAG_DIRECT`: `SourceVa` is the fragment inside the batch
  output buffer, `MediaVa` is `backing + OffsetBytes`, `DataLength` is the slot
  length. The acks ride the next `WRITE_BATCH`.
- A shutdown flush is a zero-slot `WRITE_BATCH` (`SlotCount = 0`) that carries
  the acks a worker built after its last post and completes the driver's
  partially filled write batches. Its `AckFailureCount` / `AckFailureStatus`
  are checked like a normal batch.
- One `PostEventSlot` request carries a `YUMEDISK_DISK_EVENT` output buffer.
  `StopPending` carries the driver's stop attempt in `Flags`. The probe prints
  the attempt and answers with `YumeDiskCommandAdoptStagingAck` and
  `YUMEDISK_ADOPT_STAGING_ACK { Status = 0, AdoptedCount = 0, RemainingCount =
  0, Reserved = event.Flags }`, then the event slot is posted again. The probe
  keeps no staging, so the ack reports an empty adoption. `TargetRemoved` is
  printed and stops the probe.
- The first `StopPending` can be answered late. The default delay is 4000 ms,
  past the driver's 3 second window, so the driver discards that attempt and
  rejects the ack with `STATUS_INVALID_PARAMETER` (Win32 error 87). The next
  `START STOP UNIT` takes a new attempt and is answered immediately. Pass `0`
  as the third argument to ack every event immediately. A rejected late ack
  increments `errors` and prints `adopt_ack ... sent=failed error=87`; the
  probe keeps running and re-posts the event slot.
- With a nonzero cycle count the probe removes and re-creates target 0. It
  pauses all batch and event posts, waits for every operation to leave the
  driver, calls `RemoveDisk`, then calls `CreateDisk` on the same target and
  re-posts the operations. A successful second create plus a fresh event slot
  that stays pending shows that the driver reset the target instance and its
  event latch instead of delivering an old event.
- Completions use one I/O completion port with 8 workers. Heartbeat and the
  console counters run every 2 seconds.

No large pages, AWE, cache, network, AppKernel callback, or BackendRust path is
used.

Build with Visual Studio 2026 and WDK 10.0.28000.0:

```powershell
& 'C:\opt\MicrosoftVisualStudio\2026\Community\MSBuild\Current\Bin\MSBuild.exe' `
  windows\Layer2SlotProbe\Layer2SlotProbe.vcxproj `
  -t:Rebuild -p:Configuration=Release -p:Platform=x64
```

The argument order is `[duration-seconds] [cycles] [ack-delay-ms]
[cycle-interval-seconds]`. Defaults are `900 0 4000 20`:

```powershell
# Normal run: 15 minutes, no remove/re-create, first eject acked 4 s late.
.\Layer2SlotProbe.exe 900

# Three remove/create cycles 20 s apart, first StopPending acked 4 s late.
.\Layer2SlotProbe.exe 180 3 4000 20

# Ack every StopPending immediately, two cycles 30 s apart.
.\Layer2SlotProbe.exe 120 2 0 30
```

Press Ctrl+C for a clean stop. The console prints `read_events`, `read_bytes`,
`write_slots`, `write_bytes`, `adopt_acks`, `delayed_acks`, `cycles`, and
`errors` on every heartbeat. `adopt_acks` counts only acks the driver accepted;
a late ack from an expired attempt leaves it unchanged and increments `errors`.
Both byte counters and the successful ack counter must grow while the volume is
under load. Each cycle prints `remove=ok operations_idle=ok`
and `create=ok instance_reset=behavioral latch_reset=verified repost=ok`; a
failed cycle increments `errors` and stops the run. Verify the delayed ack in
the driver log: the first attempt expires after 3 seconds, the late ack returns
`STATUS_INVALID_PARAMETER`, and the retried eject uses a new attempt and
succeeds.

On exit the probe cancels outstanding I/O, sends each worker's remaining write
acks in a zero-slot `WRITE_BATCH` and checks the returned `AckFailureCount`,
removes target 0 through `RemoveDisk`, and closes the session. Read acks that
were never posted are dropped with the disk; the driver fails those SRBs during
removal.

The KMDF control device allows only one session. Any existing AppKernel client
must close normally before this probe starts.

## Code layout

- `main.cpp`：参数解析、运行时初始化、心跳与 remove/create 循环。
- `probe/control.cpp`：控制设备发现和所有管理命令。
- `probe/read.cpp`、`probe/write.cpp`、`probe/event.cpp`：各自负责一条 batch/event 路径。
- `probe/runtime.cpp`：消息构造、停止/空闲协调、`Operation` 创建。
- `probe/lifecycle.cpp`：完成端口 worker、计数输出、remove/create 循环和清理。
- `probe/probe.h`：共享常量、`Operation` / `Runtime` 结构体和跨文件声明。
