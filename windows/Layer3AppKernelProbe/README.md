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

`ProbeDiskEvent` receives `AkDiskEventAdoptRequest` from AppKernel's event
worker. The probe has no staging, so it reports an empty adoption through
`AkReportStagingAdopted(disk, 0, 0, 0)`. That call sends
`YumeDiskCommandAdoptStagingAck` with `Status = 0`, `AdoptedCount = 0`, and
`RemainingCount = 0` from the application to the driver, which completes the
waiting eject SRB. Without this ack the system eject fails after the driver's
3 second window. `AkDiskEventTargetRemoved` is printed and does not stop the
probe.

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
  /t:Rebuild /p:Configuration=Release /p:Platform=x64

.\Layer3AppKernelProbe.exe 900
```

The final report prints the AppKernel slot statistics, the callback counters,
the direct-path counters (`read_sources`, `write_targets`, `lease_conflicts`,
lease releases and leases still held), and the adopt counters (`requests`,
`acks`, `failures`). With a formatted volume under load, `read_sources` and
`write_targets` grow while `read_calls` and `write_calls` stay near zero unless
a lease conflict forces the fallback. `adopt acks` increments once per system
eject.
