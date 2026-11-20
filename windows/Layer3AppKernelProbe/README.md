# Layer3AppKernelProbe

Third-layer probe using the existing `AppKernel.dll` public C ABI. It bypasses
BackendRust and supplies `AK_DISK_OPS` callbacks that serve media from a fixed
1 GiB regular user-mode buffer. AppKernel's own per-disk workers, batch engine,
read acknowledgement path, write acknowledgement flusher, response queue and
heartbeat remain active.

## Media callbacks

- `read_source` returns `backing + OffsetBytes` and takes one read lease over
  that range. `release_read_sources` drops the leases of the batch after the
  command carrying its acks has been settled. AppKernel therefore serves reads
  through the direct miniport copy instead of `read_bytes`.
- `write_target` returns `backing + OffsetBytes` and takes one write lease.
  `release_write_targets` drops the leases after the post carrying the DIRECT
  acks completes. AppKernel therefore keeps the fragment in the batch output
  buffer and lets the miniport copy it straight into media.
- The lease table rejects a read lease over a range held by a write lease and
  a write lease over a range held by a read lease, both with
  `AK_STATUS_NOT_SUPPORTED`. A rejected direct write falls back to
  `stage_write`, which copies into media from the slot buffer.
- `read_bytes` and `stage_write` stay in place as the fallback path and as the
  fallback buffer allocator (`acquire_write_slot_buffer` /
  `release_write_slot_buffer`).

## Eject acknowledgement

`ProbeDiskEvent` receives `AkDiskEventStopPending` from AppKernel's event
worker. `AK_DISK_EVENT.Flags` carries the driver's stop attempt. The probe has
no staging, so it reports an empty adoption through
`AkReportStagingAdopted(disk, 0, 0, 0, event.Flags)`. That call sends
`YumeDiskCommandAdoptStagingAck` with `Status = 0`, `AdoptedCount = 0`,
`RemainingCount = 0`, and `Reserved = attempt` from the application to the
driver, which completes the waiting eject SRB only while that attempt is
current. Without this ack the system eject fails after the driver's 3 second
window. `AkDiskEventTargetRemoved` is printed and does not stop the probe.

An optional second argument delays the first `StopPending` ack. The default is
`0` (ack immediately). A value above 3000 deliberately misses the driver's
window: the driver discards the attempt and returns
`AK_STATUS_INVALID_PARAMETER` (`0xC000000D`) for the late ack, and the next
eject takes a new attempt. The probe prints `ack=0xC000000D` and increments
`failures`; it does not count a late ack in `acks` or `delayed_acks`. Because
the delay runs on AppKernel's event worker, it also postpones the next event
until the late ack is sent.

The `AK_DISK*` handle is stored in `ProbeContext` after `AkCreateDisk` returns.
`AkReportStagingAdopted` is resolved with `GetProcAddress` from the loaded
`libAppKernel.dll`, together with the other exports.

## Build and run

No large pages or AWE are used. The process creates target 0 as a 1 GiB disk;
initialize and format the resulting volume before running DiskSpd against its
drive-letter file.

The executable loads `libAppKernel.dll` dynamically so it can use the existing
MinGW-built DLL without an MSVC import library. Place the DLL beside the EXE.

```powershell
& 'C:\opt\MicrosoftVisualStudio\2026\Community\MSBuild\Current\Bin\MSBuild.exe' `
  windows\Layer3AppKernelProbe\Layer3AppKernelProbe.vcxproj `
  -t:Rebuild -p:Configuration=Release -p:Platform=x64

# 15 minutes, ack every StopPending immediately.
.\Layer3AppKernelProbe.exe 900

# Ack the first StopPending after 4 seconds, past the driver's window.
.\Layer3AppKernelProbe.exe 900 4000
```

The final report prints the AppKernel slot statistics, the callback counters,
the direct-path counters (`read_sources`, `write_targets`, `lease_conflicts`,
lease releases and leases still held), and the `stop_pending_events` counters
(`stop_pending_events`, `acks`, `failures`, `delayed_acks`). With a formatted
volume under load, `read_sources` and `write_targets` grow while `read_calls`
and `write_calls` stay near zero unless a lease conflict forces the fallback.
`acks` increments once per accepted system eject; `failures` counts rejected
acks, including an old attempt; `delayed_acks` counts the delayed first ack
only when it is accepted.
