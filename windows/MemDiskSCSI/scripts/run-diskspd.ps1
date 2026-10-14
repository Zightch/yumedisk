param(
    [string]$DiskSpd = (Join-Path $PSScriptRoot 'diskspd.exe'),
    [string]$TargetFile = 'M:\diskspd-test.dat',
    [string]$OutputDirectory = (Join-Path $PSScriptRoot 'results')
)

$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null

$cases = @(
    @{ Name = 'seq-read-q1'; Args = @('-c800M', '-d15', '-W5', '-C0', '-Sh', '-L', '-b1M', '-o1', '-t1', '-w0', $TargetFile) },
    @{ Name = 'seq-read-q8'; Args = @('-d15', '-W5', '-C0', '-Sh', '-L', '-b1M', '-o8', '-t1', '-w0', $TargetFile) },
    @{ Name = 'seq-write-q1'; Args = @('-d15', '-W5', '-C0', '-Sh', '-L', '-b1M', '-o1', '-t1', '-w100', $TargetFile) },
    @{ Name = 'seq-write-q8'; Args = @('-d15', '-W5', '-C0', '-Sh', '-L', '-b1M', '-o8', '-t1', '-w100', $TargetFile) },
    @{ Name = 'rnd4k-read-q1'; Args = @('-d15', '-W5', '-C0', '-Sh', '-L', '-b4K', '-o1', '-t1', '-w0', '-r', $TargetFile) },
    @{ Name = 'rnd4k-read-q32'; Args = @('-d15', '-W5', '-C0', '-Sh', '-L', '-b4K', '-o32', '-t1', '-w0', '-r', $TargetFile) },
    @{ Name = 'rnd4k-write-q1'; Args = @('-d15', '-W5', '-C0', '-Sh', '-L', '-b4K', '-o1', '-t1', '-w100', '-r', $TargetFile) },
    @{ Name = 'rnd4k-write-q32'; Args = @('-d15', '-W5', '-C0', '-Sh', '-L', '-b4K', '-o32', '-t1', '-w100', '-r', $TargetFile) }
)

foreach ($case in $cases) {
    $outputPath = Join-Path $OutputDirectory ($case.Name + '.txt')
    $stdoutPath = Join-Path $OutputDirectory ($case.Name + '.stdout.tmp')
    $stderrPath = Join-Path $OutputDirectory ($case.Name + '.stderr.tmp')
    Write-Host "=== $($case.Name) ==="

    $process = Start-Process -FilePath $DiskSpd -ArgumentList $case.Args `
        -RedirectStandardOutput $stdoutPath -RedirectStandardError $stderrPath -PassThru
    $process | Wait-Process

    Get-Content $stdoutPath | Tee-Object -FilePath $outputPath
    Get-Content $stderrPath
    Remove-Item -LiteralPath $stdoutPath, $stderrPath -Force

    if ($process.ExitCode -ne 0) {
        throw "DiskSpd failed: $($case.Name), exit code $($process.ExitCode)"
    }
}
