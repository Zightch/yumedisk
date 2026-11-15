# Layer2SlotProbe

Layer 2 performance probe for the existing YumeDisk SCSI and KMDF drivers. It
does not link or load AppKernel or BackendRust.

The process owns one YumeDisk session and creates target 0 as a 1 GiB disk. It
allocates a fixed 1 GiB regular committed user-mode buffer, pre-faults its 4 KiB
pages, and services I/O directly through the existing slot protocol:

- write slot completion -> copy payload into the 1 GiB buffer -> write ack;
- read slot completion -> copy from the 1 GiB buffer -> read ack;
- 64 read slots and 64 write slots are kept outstanding;
- completions and acknowledgements use one I/O completion port with 8 workers;
- heartbeat runs every 2 seconds.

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

The KMDF control device allows only one session. Any existing AppKernel client
must close normally before this probe starts. Closing the probe removes its
temporary disk through the driver's normal session cleanup path.
