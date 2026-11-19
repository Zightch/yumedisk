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
- The standalone `WRITE_ACK_BATCH` command is used only on shutdown, for acks a
  worker built after its last post.
- One `PostEventSlot` request carries a `YUMEDISK_DISK_EVENT` output buffer.
  `AdoptRequest` is answered with `YumeDiskCommandAdoptStagingAck` and
  `YUMEDISK_ADOPT_STAGING_ACK { Status = 0, AdoptedCount = 0, RemainingCount =
  0 }`, then the event slot is posted again. The probe keeps no staging, so the
  ack reports an empty adoption. `TargetRemoved` is printed and stops the probe.
- Completions use one I/O completion port with 8 workers. Heartbeat and the
  console counters run every 2 seconds.

No large pages, AWE, cache, network, AppKernel callback, or BackendRust path is
used.

Build with Visual Studio 2026 and WDK 10.0.28000.0:

```powershell
& 'C:\opt\MicrosoftVisualStudio\2026\Community\MSBuild\Current\Bin\MSBuild.exe' `
  windows\Layer2SlotProbe\Layer2SlotProbe.vcxproj `
  /t:Rebuild /p:Configuration=Release /p:Platform=x64
```

Run for 15 minutes (or press Ctrl+C for a clean stop):

```powershell
.\Layer2SlotProbe.exe 900
```

The console prints `read_events`, `read_bytes`, `write_slots`, `write_bytes`,
`adopt_acks`, and `errors` on every heartbeat. Both byte counters and both
event counters must grow while the volume is under load.

On exit the probe cancels outstanding I/O, sends the remaining write acks with
`WRITE_ACK_BATCH`, removes target 0 through `RemoveDisk`, and closes the
session. Read acks that were never posted are dropped with the disk; the
driver fails those SRBs during removal.

The KMDF control device allows only one session. Any existing AppKernel client
must close normally before this probe starts.
