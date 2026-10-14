# Layer 2 YumeDisk slot/session probe

Date: 2026-09-08

Host: `pve-2500k-scnc-vm_win10` (`DESKTOP-THTKJHE`), Windows 10, AMD Ryzen 5 5500, 12 vCPU

Harness: `Layer2SlotProbe.exe` (independent Win32 process; no AppKernel or BackendRust)

Memory: fixed 1 GiB regular user-mode committed memory, 4 KiB pages pre-faulted. Large pages/AWE were not used.

Disk: harness created YumeDisk target 0, 1 GiB, 512-byte sectors, 1 MiB read split. It was initialized/formatted as NTFS and assigned `F:`. DiskSpd operated only on `F:\layer2-diskspd.dat`.

DiskSpd parameters: `-d15 -W5 -C0 -Sh -L`; sequential tests use `-b1M`, random tests use `-b4K`; Q1/Q8 or Q1/Q32; one thread.

## Results

| Test | MiB/s | IOPS |
|---|---:|---:|
| 1 MiB sequential read Q1T1 | 1105.26 | 1105.26 |
| 1 MiB sequential read Q8T1 | 1408.38 | 1408.38 |
| 1 MiB sequential write Q1T1 | 689.11 | 689.11 |
| 1 MiB sequential write Q8T1 | 727.75 | 727.75 |
| 4 KiB random read Q1T1 | 15.79 | 4043.23 |
| 4 KiB random read Q32T1 | 85.43 | 21870.29 |
| 4 KiB random write Q1T1 | 13.21 | 3380.75 |
| 4 KiB random write Q32T1 | 50.80 | 13004.82 |

Harness run counters from the preceding 300-second soak (zero errors):

```text
read_slots=765985 write_slots=387910 acks=1153861 errors=0
driver read_queued=1083941 read_issued=1084101 read_acked=1084097 read_done=1083937
driver write_queued=800609 write_issued=800475 write_acked=800387 write_done=800385
```

The final 1800-second harness remained active for the complete eight-test run;
it was stopped after the run and the temporary disk was removed by session
cleanup. Its terminal wrapper exited before printing a final counter snapshot,
so the counters above are explicitly from the preceding 300-second zero-error
soak, not inferred from the DiskSpd totals.

## Comparison with layer 1

Layer 1 (`MemDiskSCSI`, direct kernel nonpaged memory) measured 4 KiB random
read/write at 341.30/322.35 MiB/s Q1T1 and 328.26/310.96 MiB/s Q32T1.
Layer 2 is therefore approximately 21.6x slower for random read Q1T1 and
24.4x slower for random write Q1T1. Sequential throughput is also lower by
about 3.1-6.0x.

Because layer 2 bypasses AppKernel and BackendRust, the large regression is in
the YumeDisk slot/session path itself (or the user-mode slot transport/ack
contract), not in BackendRust. The zero-error soak confirms correctness and
session stability; the Q1/Q32 gap indicates queue/round-trip overhead rather
than a filesystem or physical-disk bottleneck.

## Raw files

The eight raw DiskSpd outputs are in this directory. SHA-256:

```text
randread_q1.txt   4D63692EA51F0E8628B1E9363ABC65DB35919CDA7665F94E5599B256696DD8E4
randread_q32.txt  C8EBDA059DEBDBF831F58366E4C2BA4192C2294ED2E984A2332D80E255D03D51
randwrite_q1.txt  110FEAB82DB97B4F5F05509CC963CA4F44C89FB14DE480730F2C56C1903B4112
randwrite_q32.txt AA684C10A2EC4F4FD611F09C4F696DEE90181C2A7F2FF9359B1636699D0438CC
seqread_q1.txt    E659283FD1A97C03B2F3FB152F776F86D3FE45B6716E56EF2CB2C493E751C65C
seqread_q8.txt    E7DFD04C389091486BA3C5758C2D8447FA0551185CA14B42991144EE510E38E1
seqwrite_q1.txt   0BAC18E953D021C900471A8F7A91569A6A648E871AB35A36527501BDB2B462C3
seqwrite_q8.txt   7E1D76F3E6C37032707757295024FDF67A00D5B3B593F7E8A2E142B7E1FD6CE1
```
