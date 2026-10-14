# MemDiskSCSI Layer-1 Result

Test host: `pve-2500k-scnc-vm_win10` (`DESKTOP-THTKJHE`), Windows 10, AMD
Ryzen 5 5500, 12 vCPUs, 4 KiB system pages, high-performance power plan.

Device and target:

- `Zightch MemDiskSCSI`, Virtual bus, fixed 1 GiB ordinary nonpaged pool
- GPT, NTFS with 4 KiB allocation units, volume `M:`
- File target `M:\diskspd-test.dat`, 800 MiB
- DiskSpd 2.3 amd64, SHA-256
  `DD4E57E1E8CCAF5D6437938F8AAB7F17E9A1E6D8FBA8A093006B7CADF16FAEA2`
- 5 second warm-up, 15 second measurement, one thread, latency enabled
- `-Sh`: software cache disabled and hardware write cache disabled
- The existing `tauri-client.exe` process was left running to avoid changing
  the YumeDisk environment; neither its `F:` volume nor physical-drive targets
  were accessed by this run.

| Case | MiB/s | IOPS | Average latency |
| --- | ---: | ---: | ---: |
| Sequential 1 MiB read Q1T1 | 5041.16 | 5041.16 | 0.198 ms |
| Sequential 1 MiB read Q8T1 | 4380.52 | 4380.52 | 0.228 ms |
| Sequential 1 MiB write Q1T1 | 4117.80 | 4117.80 | 0.242 ms |
| Sequential 1 MiB write Q8T1 | 3751.69 | 3751.69 | 0.266 ms |
| Random 4 KiB read Q1T1 | 341.30 | 87372.06 | 0.011 ms |
| Random 4 KiB read Q32T1 | 328.26 | 84035.81 | 0.012 ms |
| Random 4 KiB write Q1T1 | 322.35 | 82521.68 | 0.012 ms |
| Random 4 KiB write Q32T1 | 310.96 | 79606.50 | 0.012 ms |

No Disk, Storport, or NTFS warning/error was emitted in the Windows System log
during the formal run.

The direct kernel data path is orders of magnitude faster than the prior
YumeDisk 4 KiB Q1T1 read result of about 0.26 MB/s, so the original extreme
Q1 latency is not inherent to the Windows filesystem, SCSI command path, or
ordinary 4 KiB-backed memory. Absolute comparison with the screenshot results
is not strict because those measurements did not use this documented PVE host
and DiskSpd profile.

Q8/Q32 did not scale above Q1 in this probe. Each request is copied and
completed inline in `HwStartIo`, and one DiskSpd issuing thread saturates one
vCPU. This is a property of the minimal probe's completion model and should be
kept in mind when comparing high-queue-depth numbers; the Q1 latency remains
the cleanest layer-isolation signal.
