# Layer3AppKernelProbe

Third-layer probe using the public `AppKernel.dll` C ABI. It bypasses
BackendRust and supplies the media callbacks from a fixed 1 GiB buffer. The
probe has two mutually exclusive data paths selected at startup:

- `slot` (default): AppKernel's read/write workers, batch engine, read ack
  path, write ack flusher, response queue and heartbeat remain active.
- `page`: `AK_DISK_PARAMS.PageDelivery = 1` and `MediaSection` carries a
  1 GiB pagefile-backed section created by the probe. AppKernel starts no
  read/write workers and posts no batches; only the control plane runs.

## Arguments

```text
Layer3AppKernelProbe.exe [slot|page|path=slot|path=page]
                         [duration-seconds] [ack-delay-ms]
```

Defaults are `slot 900 0`. The path argument is optional; a numeric first
argument is still read as `duration-seconds` with the slot path.

```powershell
# 15 minutes on the slot path, ack every StopRequest immediately.
.\Layer3AppKernelProbe.exe slot 900

# Page path, 10 minutes.
.\Layer3AppKernelProbe.exe page 600

# Slot path, ack the first StopRequest after 4 seconds (past the window).
.\Layer3AppKernelProbe.exe slot 900 4000
```

## Slot path

- `read_source` returns `backing + OffsetBytes` and takes one read lease over
  that range. `release_read_sources` drops the leases after the command
  carrying its acks has been settled. AppKernel therefore serves reads through
  the direct miniport copy instead of `read_bytes`.
- `write_target` returns `backing + OffsetBytes` and takes one write lease.
  `release_write_targets` drops the leases after the post carrying the DIRECT
  acks completes.
- The lease table rejects a read lease over a range held by a write lease and
  a write lease over a range held by a read lease, both with
  `AK_STATUS_NOT_SUPPORTED`. A rejected direct write falls back to
  `stage_write`, which copies into the 1 GiB backing.
- `write_event_finished` is required by the slot path. The probe has no
  staging to commit, so it counts each terminal event and prints failures. The
  final report prints `write_finished` and `write_finished_failures`.
- `read_bytes` and `stage_write` remain as the fallback path, and
  `acquire_write_slot_buffer` / `release_write_slot_buffer` as the fallback
  buffer allocator.

## Page path

- The probe creates a 1 GiB pagefile-backed section and maps a view before
  `AkCreateDisk`; `PageDelivery = 1` and `MediaSection` is the section handle.
- `AK_DISK_OPS` supplies only `on_event`. The slot-path callbacks are left
  null, and AppKernel does not start read/write workers.
- On exit the probe removes the disk first, then closes the view and the
  section. The section must outlive the disk because the miniport maps the
  same pages.

## Events

- `AkDiskEventStopRequest` carries the driver's stop attempt in `Flags`. The
  probe has no staging to prepare, optionally delays the first callback and
  returns `AkEventHandled`; AppKernel submits `StopResponse` with that attempt
  and later delivers `AkDiskEventStopResult` on the same attempt with the
  final SCSI/KMDF status. The probe never sends a StopResponse itself.
- `AkDiskEventStopResult`: `Status == 0` means SCSI committed removal;
  non-zero means the eject was rejected or failed and the disk stays. The
  probe logs each result and counts `stop_results`, `stop_committed` and
  `stop_failed`.
- An optional second argument delays the first StopRequest handling. The
  default is `0` (immediate). A value above 3000 deliberately misses KMDF's
  window: AppKernel still submits the late approval, KMDF rejects it with
  `AK_STATUS_INVALID_PARAMETER` (`0xC000000D`), `StopResult` carries that
  status (`committed=0`) and the next eject takes a new attempt. Because the
  delay runs on AppKernel's event worker, it also postpones the next event
  until the callback returns.
- `AkDiskEventDeviceRemoved` is printed after a committed removal. AppKernel
  retires the disk handle after the callback returns; the probe skips
  `AkRemoveDisk` in that case.

## Build and run

No large pages or AWE are used. The process creates a 1 GiB disk; initialize
and format the resulting volume before running DiskSpd against its
drive-letter file.

The executable loads `AppKernel.dll` (falling back to `libAppKernel.dll`)
dynamically so it can use the existing MinGW-built DLL without an MSVC import
library. Place the DLL beside the EXE.

```powershell
& 'C:\opt\MicrosoftVisualStudio\2026\Community\MSBuild\Current\Bin\MSBuild.exe' `
  windows\Layer3AppKernelProbe\Layer3AppKernelProbe.vcxproj `
  -t:Rebuild -p:Configuration=Release -p:Platform=x64
```

The final report prints:

- `appkernel`: slot posts/completions, read ack commands, write ack flushes,
  ack ranges and ack range failures.
- `callbacks`: `read_calls`, `read_bytes`, `write_calls`, `write_bytes`,
  `write_finished`, `write_finished_failures`, `callback_errors`, online and
  removed responses, and response errors.
- `direct`: `read_sources`, `write_targets`, `lease_conflicts`, lease releases
  and leases still held.
- `events`: `stop_requests`, `stop_handled`, `stop_results`,
  `stop_committed`, `stop_failed`, `delayed_acks`, `device_removed`.

With a formatted volume under load on the slot path, `read_sources` and
`write_targets` grow while `read_calls` and `write_calls` stay near zero
unless a lease conflict forces the fallback. On the page path the data-plane
callbacks and AppKernel slot counters stay at zero because the miniport serves
I/O from the section.
