# MemDiskSCSI

Layer-1 performance probe for YumeDisk. This is an independent WDM Storport
virtual SCSI miniport; it does not use or modify YumeDiskSCSI, YumeDiskKMDF,
AppKernel, or BackendRust.

The driver exposes one fixed 1 GiB disk backed by ordinary nonpaged pool
memory. READ(6/10/12/16) and WRITE(6/10/12/16) copy directly between the SRB
data buffer and that allocation. No large pages, slots, user-mode session, or
backend callback participates in the data path.

## Build

Requires Visual Studio 2026 and WDK 10.0.28000.0.

```powershell
msbuild windows\MemDiskSCSI\MemDiskSCSI.vcxproj `
  /t:Rebuild /p:Configuration=Release /p:Platform=x64
```

The signed package is generated under:

```text
windows\MemDiskSCSI\x64\Release\MemDiskSCSI\
```

The package uses the repository's development signing certificate. The target
machine must trust `windows\YumeDiskCert\driver\YumeDiskDriver.cer` in both the
LocalMachine Root and TrustedPublisher stores.

## Install And Format

Run these operations from an administrator session. `devcon.exe` is supplied
by the WDK.

```powershell
pnputil /add-driver .\MemDiskSCSI.inf /install
devcon.exe install .\MemDiskSCSI.inf 'Root\MemDiskSCSI'
```

Before initialization, identify the disk by all three invariants rather than a
hard-coded disk number:

```powershell
$target = @(Get-Disk | Where-Object {
    $_.FriendlyName -eq 'Zightch MemDiskSCSI' -and
    $_.Size -eq 1073741824 -and
    $_.PartitionStyle -eq 'RAW'
})
if ($target.Count -ne 1) { throw "Expected exactly one MemDiskSCSI disk" }

Initialize-Disk -Number $target[0].Number -PartitionStyle GPT
$partition = New-Partition -DiskNumber $target[0].Number -UseMaximumSize -DriveLetter M
Format-Volume -Partition $partition -FileSystem NTFS -AllocationUnitSize 4096 `
    -NewFileSystemLabel MemDiskSCSI -Force -Confirm:$false
```

After formatting, run `scripts\run-diskspd.ps1` from an ordinary user session.
It tests a file on the volume, never a physical-drive target.

## First PVE Result

The first completed run is recorded in
`results\pve-win10-20260907\SUMMARY.md`. The driver remains installed on the
test VM as `Root\MemDiskSCSI`; its NTFS volume is mounted as `M:` for the next
comparison run.
