param(
    [int]$DurationSeconds = 20,
    [int]$ReadWorkers = 8,
    [int]$WriteWorkers = 8,
    [int]$DescribeIntervalMs = 1500,
    [int]$ChunkBytes = 61440
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "..\common\scripts\TestHarness.ps1")

$runDir = New-RunDirectory -ScenarioName "whole"
$binaries = $null
$storerProcess = $null
$clientProcess = $null

try {
    $binaries = Build-ServerBinaries -RunDirectory $runDir
    $clientExe = Build-ClientStress -RunDirectory $runDir

    $clientPort = Get-FreeTcpPort
    $clientAddr = "127.0.0.1:$clientPort"
    $claimCode = New-ClaimCode
    $backendPath = Join-Path $runDir "whole-backend.raw"
    New-SizedFile -Path $backendPath -LengthBytes (64MB)

    $storerDir = Join-Path $runDir "whole-storer"
    New-Item -ItemType Directory -Force -Path $storerDir | Out-Null
    $storerExe = Copy-BinaryToRuntimeDirectory -SourceExe $binaries.Storer -RuntimeDirectory $storerDir
    $storerConfig = @"
role = "whole"
storage_file_path = "$backendPath"
claim_code_rw = "$claimCode"
claim_code_ro = ""

[whole]
listen_addr = "$clientAddr"

[storer]
gateway_addr = "127.0.0.1:9836"
gateway_token = ""

[network]
compression_enabled = true
"@
    Write-TextFile -Path (Join-Path $storerDir "config.toml") -Content $storerConfig

    $traceDir = Join-Path $runDir "trace"
    $logDir = Join-Path $runDir "logs"
    $storerProcess = Start-LoggedProcess `
        -FilePath $storerExe `
        -WorkingDirectory $storerDir `
        -StdoutPath (Join-Path $logDir "whole-storer.stdout.log") `
        -StderrPath (Join-Path $logDir "whole-storer.stderr.log") `
        -Environment @{
            YUMEDISK_TRACE_PATH = (Join-Path $traceDir "whole-server.ndjson")
            YUMEDISK_TRACE_PROCESS = "whole-server"
        }

    Wait-TcpReady -Address $clientAddr -TimeoutSeconds 10

    $clientProcess = Start-LoggedProcess `
        -FilePath $clientExe `
        -WorkingDirectory $runDir `
        -StdoutPath (Join-Path $logDir "client-whole.stdout.log") `
        -StderrPath (Join-Path $logDir "client-whole.stderr.log") `
        -ArgumentList @(
            "--addr", $clientAddr,
            "--claim-code", $claimCode,
            "--duration-secs", "$DurationSeconds",
            "--read-workers", "$ReadWorkers",
            "--write-workers", "$WriteWorkers",
            "--describe-interval-ms", "$DescribeIntervalMs",
            "--chunk-bytes", "$ChunkBytes"
        ) `
        -Environment @{
            YUMEDISK_TRACE_PATH = (Join-Path $traceDir "client-whole.ndjson")
            YUMEDISK_TRACE_PROCESS = "client-whole"
            YUMEDISK_CONN_HEARTBEAT_INTERVAL_MS = "500"
            YUMEDISK_CONN_HEARTBEAT_TIMEOUT_MS = "1500"
        }

    $clientProcess.WaitForExit()
    if ($clientProcess.ExitCode -ne 0) {
        throw "client-whole exited with code $($clientProcess.ExitCode)"
    }
}
finally {
    Stop-ProcessTree -Process $clientProcess
    Stop-ProcessTree -Process $storerProcess
}

& (Join-Path $PSScriptRoot "..\common\scripts\merge-trace.ps1") -TraceDirectory (Join-Path $runDir "trace") -OutputPath (Join-Path $runDir "merged.ndjson")
& (Join-Path $PSScriptRoot "..\common\scripts\assert-trace.ps1") -MergedTracePath (Join-Path $runDir "merged.ndjson")

Write-Host "whole regression completed: $runDir"
