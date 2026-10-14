# Layer3AppKernelProbe

Third-layer probe using the existing `AppKernel.dll` public C ABI. It bypasses
BackendRust and supplies `AK_DISK_OPS` callbacks that read and write a fixed 1
GiB regular user-mode buffer. AppKernel's own per-disk workers, slot engine,
read acknowledgement path, write acknowledgement flusher, response queue and
heartbeat remain active.

No large pages/AWE are used. The process creates target 0 as a 1 GiB disk;
initialize and format the resulting volume before running DiskSpd against its
drive-letter file.

The executable loads `libAppKernel.dll` dynamically so it can use the existing
MinGW-built DLL without an MSVC import library. Place the DLL beside the EXE.
