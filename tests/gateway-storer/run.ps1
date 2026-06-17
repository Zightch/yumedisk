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

$runDir = New-RunDirectory -ScenarioName "gateway-storer"
$binaries = $null
$gatewayProcess = $null
$storerProcess = $null
$clientProcess = $null

try {
    $binaries = Build-ServerBinaries -RunDirectory $runDir
    $clientExe = Build-ClientStress -RunDirectory $runDir

    $clientPort = Get-FreeTcpPort
    $storerPort = Get-FreeTcpPort
    $clientAddr = "127.0.0.1:$clientPort"
    $storerAddr = "127.0.0.1:$storerPort"
    $gatewayToken = New-GatewayToken
    $claimCode = New-ClaimCode
    $backendPath = Join-Path $runDir "gateway-storer-backend.raw"
    New-SizedFile -Path $backendPath -LengthBytes (64MB)

    $gatewayDir = Join-Path $runDir "gateway"
    $storerDir = Join-Path $runDir "storer"
    New-Item -ItemType Directory -Force -Path $gatewayDir | Out-Null
    New-Item -ItemType Directory -Force -Path $storerDir | Out-Null
    $gatewayExe = Copy-BinaryToRuntimeDirectory -SourceExe $binaries.Gateway -RuntimeDirectory $gatewayDir
    $storerExe = Copy-BinaryToRuntimeDirectory -SourceExe $binaries.Storer -RuntimeDirectory $storerDir

    $gatewayConfig = @"
[client]
listen_addr = "$clientAddr"

[storer]
listen_addr = "$storerAddr"
gateway_token = "$gatewayToken"
"@
    Write-TextFile -Path (Join-Path $gatewayDir "config.toml") -Content $gatewayConfig

    $storerConfig = @"
role = "storer"
storage_file_path = "$backendPath"
claim_code_rw = "$claimCode"
claim_code_ro = ""

[whole]
listen_addr = "127.0.0.1:9736"

[storer]
gateway_addr = "$storerAddr"
gateway_token = "$gatewayToken"

[network]
compression_enabled = true
"@
    Write-TextFile -Path (Join-Path $storerDir "config.toml") -Content $storerConfig

    $traceDir = Join-Path $runDir "trace"
    $logDir = Join-Path $runDir "logs"

    $gatewayProcess = Start-LoggedProcess `
        -FilePath $gatewayExe `
        -WorkingDirectory $gatewayDir `
        -StdoutPath (Join-Path $logDir "gateway.stdout.log") `
        -StderrPath (Join-Path $logDir "gateway.stderr.log") `
        -Environment @{
            YUMEDISK_TRACE_PATH = (Join-Path $traceDir "gateway.ndjson")
            YUMEDISK_TRACE_PROCESS = "gateway"
            YUMEDISK_LINK_HEARTBEAT_INTERVAL_MS = "500"
            YUMEDISK_LINK_HEARTBEAT_TIMEOUT_MS = "1500"
        }

    Wait-TcpReady -Address $clientAddr -TimeoutSeconds 10
    Wait-TcpReady -Address $storerAddr -TimeoutSeconds 10

    $storerProcess = Start-LoggedProcess `
        -FilePath $storerExe `
        -WorkingDirectory $storerDir `
        -StdoutPath (Join-Path $logDir "storer.stdout.log") `
        -StderrPath (Join-Path $logDir "storer.stderr.log") `
        -Environment @{
            YUMEDISK_TRACE_PATH = (Join-Path $traceDir "storer.ndjson")
            YUMEDISK_TRACE_PROCESS = "storer"
            YUMEDISK_STORER_LINK_HEARTBEAT_TIMEOUT_MS = "3000"
        }

    $clientProcess = Start-LoggedProcess `
        -FilePath $clientExe `
        -WorkingDirectory $runDir `
        -StdoutPath (Join-Path $logDir "client-gateway.stdout.log") `
        -StderrPath (Join-Path $logDir "client-gateway.stderr.log") `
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
            YUMEDISK_TRACE_PATH = (Join-Path $traceDir "client-gateway.ndjson")
            YUMEDISK_TRACE_PROCESS = "client-gateway"
            YUMEDISK_CONN_HEARTBEAT_INTERVAL_MS = "500"
            YUMEDISK_CONN_HEARTBEAT_TIMEOUT_MS = "1500"
        }

    $clientProcess.WaitForExit()
    if ($clientProcess.ExitCode -ne 0) {
        throw "client-gateway exited with code $($clientProcess.ExitCode)"
    }
}
finally {
    Stop-ProcessTree -Process $clientProcess
    Stop-ProcessTree -Process $storerProcess
    Stop-ProcessTree -Process $gatewayProcess
}

& (Join-Path $PSScriptRoot "..\common\scripts\merge-trace.ps1") -TraceDirectory (Join-Path $runDir "trace") -OutputPath (Join-Path $runDir "merged.ndjson")
& (Join-Path $PSScriptRoot "..\common\scripts\assert-trace.ps1") -MergedTracePath (Join-Path $runDir "merged.ndjson")

Write-Host "gateway-storer regression completed: $runDir"
