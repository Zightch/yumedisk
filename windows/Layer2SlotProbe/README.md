# Layer2SlotProbe

Layer 2 probe for the YumeDisk SCSI and KMDF drivers. It speaks the public
driver/app wire protocol directly and does not link or load AppKernel or
BackendRust. It owns one session and one fixed 1 GiB disk whose opaque id is
`1`; the probe assigns that id itself because no AppKernel is present.

The probe has two mutually exclusive data paths, selected at startup:

- `slot` (default): the driver posts read and write batches to the probe.
- `page`: the probe creates a 1 GiB pagefile-backed section and hands its
  handle to `CreateDisk`; the miniport maps the same pages and serves system
  I/O without a userspace round trip.

## Arguments

```text
Layer2SlotProbe.exe [slot|page|path=slot|path=page]
                    [duration-seconds] [cycles] [ack-delay-ms]
                    [cycle-interval-seconds]
```

Defaults are `slot 900 0 4000 20`. The path argument is optional; a numeric
first argument is still read as `duration-seconds` with the slot path.

```powershell
# 15 minutes on the slot path, first eject acked 4 s late.
.\Layer2SlotProbe.exe slot 900

# Page path, 10 minutes, no remove/create cycles.
.\Layer2SlotProbe.exe page 600

# Three slot-path remove/create cycles 20 s apart.
.\Layer2SlotProbe.exe slot 180 3 4000 20
```

## Slot path

- The process allocates a fixed 1 GiB committed buffer and pre-faults its
  4 KiB pages.
- 4 read workers each keep one one-slot `READ_BATCH` outstanding. A worker
  posts the next batch on completion, carrying the previous batch's acks.
  Each read ack uses `PayloadVa = backing + OffsetBytes`, so the miniport
  copies the backing bytes straight into the SRB. One-slot batches keep
  serial system reads (for example the enumeration read at LBA 0) from
  waiting for a partially filled batch: SCSI only retires a partial read
  batch when a new batch is submitted.
- 4 write workers each keep one `WRITE_BATCH` of 8 slots outstanding.
  `SlotCapacity` is `YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + 1 MiB`. A
  completion builds one DIRECT ack per filled slot: `SourceVa` is the fragment
  inside the batch output buffer, `MediaVa` is `backing + OffsetBytes`.
- A shutdown flush is a zero-slot `WRITE_BATCH` that carries the acks a worker
  built after its last post.
- One `PostEventSlot` request carries a `YUMEDISK_SUBMIT_EVENT_SLOT` payload
  and a `YUMEDISK_DISK_EVENT` output buffer.

## Page path

- The process creates a 1 GiB pagefile-backed section with
  `CreateFileMapping(INVALID_HANDLE_VALUE, ..., PAGE_READWRITE, ...)`, maps a
  view with `MapViewOfFile`, and pre-faults the view.
- `CreateDisk.Flags` sets `YUMEDISK_CREATE_DISK_FLAG_PAGE` and
  `MediaSection` carries the section handle.
- No `READ_BATCH` or `WRITE_BATCH` is posted. Only the event slot, heartbeat,
  `RemoveDisk`, and cleanup run. If a batch were posted anyway, the driver
  would complete it idle; the probe never posts one.
- On exit the probe removes the disk first, then closes the view and the
  section.

## Events and lifecycle

- `StopRequest` carries the driver's stop attempt in `Flags` and KMDF's deadline
  in `Deadline` (unbiased time). The probe ignores the deadline and answers with
  `YUMEDISK_STOP_RESPONSE { Status = 0, Attempt = event.Flags }`. There are no
  adopted/remaining counts in the payload.
- For an approval (`Status = 0`) KMDF keeps the `StopResponse` IOCTL pending
  until SCSI commits `Removing` or rejects the decision. The reply header
  `Status` is `0` only when SCSI committed removal; then `DeviceRemoved`
  follows. A non-zero reply status means the eject failed and the device stays.
- The first `StopRequest` can be answered late. The default delay is 4000 ms,
  past the driver's 3 second window, so KMDF rejects that attempt's response
  with `STATUS_INVALID_PARAMETER` (`0xC000000D`) and keeps the device. The next
  `START STOP UNIT` takes a new attempt and is answered immediately. Pass `0`
  as `ack-delay-ms` to ack every event immediately.
- `DeviceRemoved` is printed and stops the probe.
- `CreateDisk` no longer carries a target. The disk id travels in the message
  header `DiskHandle`. After `CreateDisk` returns, the probe starts I/O
  immediately; if the first batches return `DEVICE_NOT_READY` while the SCSI
  unit is still becoming ready, the probe retries them for up to 5 seconds
  (50 x 100 ms) and reports `not_ready_retries`.
- With a nonzero cycle count the probe pauses all posts, removes the disk,
  waits for every operation to leave the driver, creates the same disk handle
  again, and re-posts the operations. The session event slot is not part of
  that re-post loop; if it completes with an error during the cycle window the
  worker re-posts it immediately so events are never silently lost. A fresh
  event slot that stays pending shows that no stale event record from the
  removed instance was delivered.

Completions use one I/O completion port with 8 workers on the slot path and
one worker on the page path. Heartbeat and the console counters run every 2
seconds.

## Build

```powershell
& 'C:\opt\MicrosoftVisualStudio\2026\Community\MSBuild\Current\Bin\MSBuild.exe' `
  windows\Layer2SlotProbe\Layer2SlotProbe.vcxproj `
  -t:Rebuild -p:Configuration=Release -p:Platform=x64
```

Press Ctrl+C for a clean stop. The console prints `path`, `read_events`,
`read_bytes`, `write_slots`, `write_bytes`, `stop_acks`, `delayed_acks`,
`cycles`, `not_ready_retries`, and `errors` on every heartbeat. Both byte
counters and the successful ack counter must grow while the volume is under
load. Each cycle prints `remove=ok operations_idle=ok` and
`create=ok instance_reset=behavioral event_reset=verified repost=ok`.

On exit the probe cancels outstanding I/O, sends each worker's remaining write
acks in a zero-slot `WRITE_BATCH`, removes the disk through `RemoveDisk`, and
closes the session. Read acks that were never posted are dropped with the
disk; the driver fails those SRBs during removal.

The KMDF control device allows only one session. Any existing AppKernel client
must close normally before this probe starts.

## Code layout

- `main.cpp`: argument parsing, path selection, runtime setup, heartbeat and
  remove/create cycles.
- `probe/control.cpp`: control device discovery and all management commands.
- `probe/read.cpp`, `probe/write.cpp`, `probe/event.cpp`: one batch/event path
  each.
- `probe/runtime.cpp`: message construction, media allocation, stop/idle
  coordination, `Operation` creation.
- `probe/lifecycle.cpp`: completion-port workers, counter output,
  remove/create cycles and cleanup.
- `probe/probe.h`: shared constants, `Operation` / `Runtime` structures and
  cross-file declarations.
