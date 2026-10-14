# Layer 3 AppKernel callback probe

Date: 2026-09-08

Host: `pve-2500k-scnc-vm_win10` (`DESKTOP-THTKJHE`), Windows 10, AMD Ryzen 5 5500, 12 vCPU

Harness: `Layer3AppKernelProbe.exe` using the existing `libAppKernel.dll` public C ABI. BackendRust and the existing YumeDisk driver were not used.

Memory: fixed 1 GiB regular user-mode committed memory, with each 4 KiB page pre-faulted. Large pages/AWE were not used.

AppKernel disk configuration: target 0, 1 GiB, 512-byte sectors, queue depth 128, 1 MiB read split, 1 MiB write slots, 8 read workers, 8 write workers, acknowledgement batch size 64. Read and write callbacks copied directly between AppKernel buffers/slots and the fixed user-mode buffer.

Disk: the harness-created target was initialized and formatted as NTFS and assigned `F:`. DiskSpd operated only on `F:\layer3-diskspd.dat`; no physical disk number was tested.

DiskSpd parameters: `-d15 -W5 -C0 -Sh -L`; sequential tests use `-b1M`, random tests use `-b4K`; Q1/Q8 or Q1/Q32; one thread.

## Results

| Test | MiB/s | IOPS |
|---|---:|---:|
| 1 MiB sequential read Q1T1 | 61.91 | 61.91 |
| 1 MiB sequential read Q8T1 | 926.94 | 926.94 |
| 1 MiB sequential write Q1T1 | 428.37 | 428.37 |
| 1 MiB sequential write Q8T1 | 486.89 | 486.89 |
| 4 KiB random read Q1T1 | 0.24 | 62.68 |
| 4 KiB random read Q32T1 | 29.42 | 7531.19 |
| 4 KiB random write Q1T1 | 9.17 | 2348.12 |
| 4 KiB random write Q32T1 | 35.69 | 9135.75 |

The eight DiskSpd commands all exited with code 0. The first sequential-read report contains DiskSpd's ordinary-permission warning that `SeManageVolumePrivilege` was unavailable, so valid-file-size preparation was slower; this does not indicate a test failure.

## AppKernel counters

The probe ran for 300 seconds and exited naturally after the complete DiskSpd run. AppKernel reported:

```text
read_posts=464803 read_completions=464675 read_acks=464675
write_posts=531123 write_completions=530995
ack_flushes=202060 ack_ranges=530995 committed=530995 rejected=0
callbacks read_calls=464541 read_bytes=21225820160
write_calls=530838 write_bytes=20678557696 callback_errors=0
online=1 committed=530995 rejected=0 response_errors=0
```

The small post/completion/callback differences are requests still in flight during shutdown; there were no callback errors, rejected writes, or response errors.

## Layer isolation conclusion

Layer 1 (`MemDiskSCSI`, direct kernel nonpaged memory) measured 5041.16/4380.52 MiB/s sequential read Q1/Q8 and 341.30/328.26 MiB/s 4 KiB random read Q1/Q32. Layer 2 (YumeDisk slot/session probe) measured 1105.26/1408.38 MiB/s sequential read and 15.79/85.43 MiB/s random read. Layer 3 is slower than layer 2, especially at Q1: random read is 0.24 MiB/s versus 15.79 MiB/s, and sequential read is 61.91 MiB/s versus 1105.26 MiB/s.

Q8/Q32 improves substantially while Q1 collapses, and the callback/response error counters remain zero. This points to AppKernel's worker wake-up, slot polling, response and acknowledgement scheduling as the dominant layer-3 cost, rather than the ordinary user-mode `memcpy` or a correctness failure. Because BackendRust is absent from this probe, these results do not support attributing the regression to BackendRust; the next isolation target is AppKernel scheduling/queue handling and its interaction with the slot/session transport.

## Raw files

The eight raw DiskSpd outputs are in this directory. SHA-256:

```text
randread_q1.txt   44400CE8AD9A02B75F4AD1743D661C6053DE9E4A3D99C2B5E40B63385297730C
randread_q32.txt  97D3C8EF336D23AF9655AEFF56DB42AC8C030046156579F62895143DC0205010
randwrite_q1.txt  CD44893664F448340450F93BF5DB457B3512917C013A94DE3537ABA279451E6B
randwrite_q32.txt 6F7F7495009D92B06F89C8BB2BFD894B50FFFEA986A8C9878385E82FAA8D698D
seqread_q1.txt    0C58DCF8070D417C643CA9659AAE730E586BB870E66EA323214B266B228F9376
seqread_q8.txt    820CD7B2546AAB6E41D2E44C100139204D5E24284E3D4665916E0E3F0DE10412
seqwrite_q1.txt   E6811AA4ED070E548853F7FC4CC695899A06F2767CB576C976919008F9491CE9
seqwrite_q8.txt   EF38054EE927F0815961B22E74E9A18CCFC05E60DB92C7AA677200379B55E284
```
