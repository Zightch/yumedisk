param(
    [Parameter(Mandatory = $true)][string]$Drive,
    [Parameter(Mandatory = $true)][int]$RustPid,
    [Parameter(Mandatory = $true)][string]$OutDir,
    [string]$Label = 'disk',
    [int]$Rounds = 5,
    [int]$Duration = 10,
    [int]$Warmup = 2,
    [string]$FileSize = '512M',
    [string]$DiskSpd = (Join-Path $PSScriptRoot 'diskspd.exe')
)

$ErrorActionPreference = 'Stop'
$diskSpd = $DiskSpd
$target = "${Drive}:\diskspd-test.dat"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$coreCount = [Environment]::ProcessorCount
$sampleIntervalMs = 200

$cases = @(
    @{ Name = 'rnd4k-read-q1';  Block = '4K';  Queue = 1;  Threads = 1;  Random = $true;  Write = 0 },
    @{ Name = 'rnd4k-read-q32'; Block = '4K';  Queue = 32; Threads = 1;  Random = $true;  Write = 0 },
    @{ Name = 'rnd4k-write-q1'; Block = '4K';  Queue = 1;  Threads = 1;  Random = $true;  Write = 100 },
    @{ Name = 'rnd4k-write-q32'; Block = '4K'; Queue = 32; Threads = 1;  Random = $true;  Write = 100 },
    @{ Name = 'seq1m-read-q1';  Block = '1M';  Queue = 1;  Threads = 1;  Random = $false; Write = 0 },
    @{ Name = 'seq1m-read-q8';  Block = '1M';  Queue = 8;  Threads = 1;  Random = $false; Write = 0 },
    @{ Name = 'seq1m-write-q1'; Block = '1M';  Queue = 1;  Threads = 1;  Random = $false; Write = 100 },
    @{ Name = 'seq1m-write-q8'; Block = '1M';  Queue = 8;  Threads = 1;  Random = $false; Write = 100 }
)

function Parse-TotalLine {
    param([string]$Text, [string]$Section)
    $index = $Text.IndexOf("$Section IO")
    if ($index -lt 0) { return @{ Mbps = 0.0; Iops = 0.0 } }
    $tail = $Text.Substring($index)
    $match = [regex]::Match($tail, 'total:\s+\d+\s+\|\s+\d+\s+\|\s+([\d.]+)\s+\|\s+([\d.]+)')
    if (-not $match.Success) { return @{ Mbps = 0.0; Iops = 0.0 } }
    return @{ Mbps = [double]$match.Groups[1].Value; Iops = [double]$match.Groups[2].Value }
}

function Get-Median {
    param([double[]]$Values)
    $sorted = $Values | Sort-Object
    $count = $sorted.Count
    if ($count -eq 0) { return 0.0 }
    if ($count % 2 -eq 1) { return [double]$sorted[[int](($count - 1) / 2)] }
    return ([double]$sorted[$count / 2 - 1] + [double]$sorted[$count / 2]) / 2.0
}

$rows = New-Object System.Collections.Generic.List[object]

foreach ($case in $cases) {
    for ($round = 1; $round -le $Rounds; $round++) {
        $stdoutPath = Join-Path $OutDir ("{0}-{1}-r{2}.txt" -f $Label, $case.Name, $round)
        $stderrPath = Join-Path $OutDir ("{0}-{1}-r{2}.err.txt" -f $Label, $case.Name, $round)
        $diskArgs = @(
            "-c$FileSize", "-d$Duration", "-W$Warmup", '-C0', '-Su', '-L',
            "-b$($case.Block)", "-o$($case.Queue)", "-t$($case.Threads)"
        )
        if ($case.Random) { $diskArgs += '-r' }
        $diskArgs += "-w$($case.Write)"
        if ($case.Write -gt 0) { $diskArgs += '-Z' }
        $diskArgs += $target

        $proc = Get-Process -Id $RustPid
        $baseUser = $proc.UserProcessorTime.TotalSeconds
        $baseKernel = $proc.PrivilegedProcessorTime.TotalSeconds
        $baseTotal = $proc.TotalProcessorTime.TotalSeconds
        $lastUser = $baseUser
        $lastKernel = $baseKernel
        $peakUser = 0.0
        $peakKernel = 0.0
        $peakWs = 0.0
        $peakPrivate = 0.0
        $watch = [System.Diagnostics.Stopwatch]::StartNew()

        $process = Start-Process -FilePath $diskSpd `
            -ArgumentList $diskArgs -RedirectStandardOutput $stdoutPath -RedirectStandardError $stderrPath -PassThru
        while (-not $process.HasExited) {
            Start-Sleep -Milliseconds $sampleIntervalMs
            try {
                $proc.Refresh()
                $user = $proc.UserProcessorTime.TotalSeconds
                $kernel = $proc.PrivilegedProcessorTime.TotalSeconds
                $userDelta = $user - $lastUser
                $kernelDelta = $kernel - $lastKernel
                $lastUser = $user
                $lastKernel = $kernel
                $peakUser = [Math]::Max($peakUser, $userDelta * 1000.0 / $sampleIntervalMs * 100.0)
                $peakKernel = [Math]::Max($peakKernel, $kernelDelta * 1000.0 / $sampleIntervalMs * 100.0)
                $peakWs = [Math]::Max($peakWs, $proc.WorkingSet64 / 1MB)
                $peakPrivate = [Math]::Max($peakPrivate, $proc.PrivateMemorySize64 / 1MB)
            } catch {
                break
            }
        }
        $watch.Stop()
        $process.WaitForExit()

        try { $proc.Refresh() } catch {}
        $endUser = $proc.UserProcessorTime.TotalSeconds
        $endKernel = $proc.PrivilegedProcessorTime.TotalSeconds
        $endTotal = $proc.TotalProcessorTime.TotalSeconds
        $wall = [Math]::Max($watch.Elapsed.TotalSeconds, 0.001)

        $text = Get-Content -LiteralPath $stdoutPath -Raw -ErrorAction SilentlyContinue
        $read = Parse-TotalLine -Text $text -Section 'Read'
        $write = Parse-TotalLine -Text $text -Section 'Write'

        $rows.Add([pscustomobject]@{
            label = $Label
            case = $case.Name
            round = $round
            read_mbps = [Math]::Round($read.Mbps, 3)
            read_iops = [Math]::Round($read.Iops, 3)
            write_mbps = [Math]::Round($write.Mbps, 3)
            write_iops = [Math]::Round($write.Iops, 3)
            cpu_total_s = [Math]::Round($endTotal - $baseTotal, 4)
            cpu_user_s = [Math]::Round($endUser - $baseUser, 4)
            cpu_kernel_s = [Math]::Round($endKernel - $baseKernel, 4)
            avg_user_machine_pct = [Math]::Round(($endUser - $baseUser) / $wall / $coreCount * 100.0, 3)
            avg_kernel_machine_pct = [Math]::Round(($endKernel - $baseKernel) / $wall / $coreCount * 100.0, 3)
            peak_user_one_core_pct = [Math]::Round($peakUser, 3)
            peak_kernel_one_core_pct = [Math]::Round($peakKernel, 3)
            ws_peak_mb = [Math]::Round($peakWs, 3)
            private_peak_mb = [Math]::Round($peakPrivate, 3)
            ws_end_mb = [Math]::Round($proc.WorkingSet64 / 1MB, 3)
            wall_s = [Math]::Round($wall, 3)
            exit_code = $process.ExitCode
        })
        Remove-Item -LiteralPath $stdoutPath, $stderrPath -Force -ErrorAction SilentlyContinue
    }
}

$rows | Export-Csv -NoTypeInformation -Encoding UTF8 (Join-Path $OutDir "rounds-$Label.csv")

$summary = foreach ($group in ($rows | Group-Object case)) {
    $first = $group.Group[0]
    [pscustomobject]@{
        label = $Label
        case = $group.Name
        read_mbps = [Math]::Round((Get-Median ($group.Group.read_mbps)), 3)
        read_iops = [Math]::Round((Get-Median ($group.Group.read_iops)), 3)
        write_mbps = [Math]::Round((Get-Median ($group.Group.write_mbps)), 3)
        write_iops = [Math]::Round((Get-Median ($group.Group.write_iops)), 3)
        cpu_total_s = [Math]::Round((Get-Median ($group.Group.cpu_total_s)), 4)
        cpu_user_s = [Math]::Round((Get-Median ($group.Group.cpu_user_s)), 4)
        cpu_kernel_s = [Math]::Round((Get-Median ($group.Group.cpu_kernel_s)), 4)
        avg_user_machine_pct = [Math]::Round((Get-Median ($group.Group.avg_user_machine_pct)), 3)
        avg_kernel_machine_pct = [Math]::Round((Get-Median ($group.Group.avg_kernel_machine_pct)), 3)
        peak_user_one_core_pct = [Math]::Round((Get-Median ($group.Group.peak_user_one_core_pct)), 3)
        peak_kernel_one_core_pct = [Math]::Round((Get-Median ($group.Group.peak_kernel_one_core_pct)), 3)
        ws_peak_mb = [Math]::Round((Get-Median ($group.Group.ws_peak_mb)), 3)
        private_peak_mb = [Math]::Round((Get-Median ($group.Group.private_peak_mb)), 3)
        ws_end_mb = [Math]::Round((Get-Median ($group.Group.ws_end_mb)), 3)
        rounds = $group.Count
        exit_codes = ($group.Group.exit_code | Sort-Object -Unique) -join ','
    }
}
$summary | Export-Csv -NoTypeInformation -Encoding UTF8 (Join-Path $OutDir "summary-$Label.csv")
$summary | Format-Table -AutoSize
