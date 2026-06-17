Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

function Get-RepoRoot {
    return [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "..\..\.."))
}

function Get-TestsRoot {
    return Join-Path (Get-RepoRoot) "tests"
}

function Get-OutputRoot {
    $path = Join-Path (Get-TestsRoot) "out"
    New-Item -ItemType Directory -Force -Path $path | Out-Null
    return $path
}

function New-RunDirectory {
    param(
        [Parameter(Mandatory = $true)][string]$ScenarioName
    )

    $timestamp = Get-Date -Format "yyyyMMdd-HHmmss"
    $path = Join-Path (Get-OutputRoot) "$ScenarioName\$timestamp"
    New-Item -ItemType Directory -Force -Path $path | Out-Null
    New-Item -ItemType Directory -Force -Path (Join-Path $path "logs") | Out-Null
    New-Item -ItemType Directory -Force -Path (Join-Path $path "trace") | Out-Null
    New-Item -ItemType Directory -Force -Path (Join-Path $path "bin") | Out-Null
    return $path
}

function Get-FreeTcpPort {
    $listener = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)
    $listener.Start()
    try {
        return $listener.LocalEndpoint.Port
    }
    finally {
        $listener.Stop()
    }
}

function New-AlphaNumericString {
    param(
        [Parameter(Mandatory = $true)][int]$Length
    )

    $alphabet = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
    $bytes = [byte[]]::new($Length)
    [System.Security.Cryptography.RandomNumberGenerator]::Fill($bytes)
    $chars = [char[]]::new($Length)
    for ($index = 0; $index -lt $Length; $index++) {
        $chars[$index] = $alphabet[$bytes[$index] % $alphabet.Length]
    }
    return -join $chars
}

function New-ClaimCode {
    return New-AlphaNumericString -Length 80
}

function New-GatewayToken {
    return New-AlphaNumericString -Length 64
}

function New-SizedFile {
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][long]$LengthBytes
    )

    $directory = Split-Path -Parent $Path
    if ($directory) {
        New-Item -ItemType Directory -Force -Path $directory | Out-Null
    }
    $stream = [System.IO.File]::Open($Path, [System.IO.FileMode]::Create, [System.IO.FileAccess]::Write, [System.IO.FileShare]::Read)
    try {
        $stream.SetLength($LengthBytes)
    }
    finally {
        $stream.Dispose()
    }
}

function Write-TextFile {
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][string]$Content
    )

    $directory = Split-Path -Parent $Path
    if ($directory) {
        New-Item -ItemType Directory -Force -Path $directory | Out-Null
    }
    [System.IO.File]::WriteAllText($Path, $Content, [System.Text.UTF8Encoding]::new($false))
}

function Build-ServerBinaries {
    param(
        [Parameter(Mandatory = $true)][string]$RunDirectory
    )

    $repoRoot = Get-RepoRoot
    $serverRoot = Join-Path $repoRoot "server"
    $binRoot = Join-Path $RunDirectory "bin"
    $gatewayExe = Join-Path $binRoot "gateway.exe"
    $storerExe = Join-Path $binRoot "storer.exe"

    Push-Location $serverRoot
    try {
        & go build -o $gatewayExe .\cmd\gateway
        if ($LASTEXITCODE -ne 0) {
            throw "go build gateway failed"
        }
        & go build -o $storerExe .\cmd\storer
        if ($LASTEXITCODE -ne 0) {
            throw "go build storer failed"
        }
    }
    finally {
        Pop-Location
    }
    return @{
        Gateway = $gatewayExe
        Storer  = $storerExe
    }
}

function Build-ClientStress {
    param(
        [Parameter(Mandatory = $true)][string]$RunDirectory
    )

    $repoRoot = Get-RepoRoot
    $manifestPath = Join-Path $repoRoot "tests\common\client-stress\Cargo.toml"
    $targetDir = Join-Path $RunDirectory "cargo-target"
    & cargo build --manifest-path $manifestPath --target-dir $targetDir
    if ($LASTEXITCODE -ne 0) {
        throw "cargo build client-stress failed"
    }
    return Join-Path $targetDir "debug\client-stress.exe"
}

function Copy-BinaryToRuntimeDirectory {
    param(
        [Parameter(Mandatory = $true)][string]$SourceExe,
        [Parameter(Mandatory = $true)][string]$RuntimeDirectory
    )

    New-Item -ItemType Directory -Force -Path $RuntimeDirectory | Out-Null
    $destination = Join-Path $RuntimeDirectory ([System.IO.Path]::GetFileName($SourceExe))
    Copy-Item -Force -Path $SourceExe -Destination $destination
    return $destination
}

function Start-LoggedProcess {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [Parameter(Mandatory = $true)][string]$WorkingDirectory,
        [Parameter(Mandatory = $true)][string]$StdoutPath,
        [Parameter(Mandatory = $true)][string]$StderrPath,
        [string[]]$ArgumentList = @(),
        [hashtable]$Environment = @{}
    )

    $saved = @{}
    foreach ($entry in $Environment.GetEnumerator()) {
        $saved[$entry.Key] = [Environment]::GetEnvironmentVariable($entry.Key, "Process")
        [Environment]::SetEnvironmentVariable($entry.Key, [string]$entry.Value, "Process")
    }

    try {
        $process = Start-Process `
            -FilePath $FilePath `
            -ArgumentList $ArgumentList `
            -WorkingDirectory $WorkingDirectory `
            -RedirectStandardOutput $StdoutPath `
            -RedirectStandardError $StderrPath `
            -PassThru `
            -WindowStyle Hidden
        return $process
    }
    finally {
        foreach ($entry in $Environment.GetEnumerator()) {
            [Environment]::SetEnvironmentVariable($entry.Key, $saved[$entry.Key], "Process")
        }
    }
}

function Stop-ProcessTree {
    param(
        [Parameter(Mandatory = $true)]$Process
    )

    if ($null -eq $Process) {
        return
    }
    if ($Process.HasExited) {
        return
    }
    Stop-Process -Id $Process.Id -Force
}

function Wait-TcpReady {
    param(
        [Parameter(Mandatory = $true)][string]$Address,
        [int]$TimeoutSeconds = 10
    )

    $parts = $Address.Split(":")
    if ($parts.Length -ne 2) {
        throw "address must be host:port, got $Address"
    }
    $hostName = $parts[0]
    $port = [int]$parts[1]
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)

    while ((Get-Date) -lt $deadline) {
        $client = [System.Net.Sockets.TcpClient]::new()
        try {
            $async = $client.BeginConnect($hostName, $port, $null, $null)
            if ($async.AsyncWaitHandle.WaitOne(200) -and $client.Connected) {
                $client.EndConnect($async)
                return
            }
        }
        catch {
        }
        finally {
            $client.Dispose()
        }
        Start-Sleep -Milliseconds 200
    }

    throw "timed out waiting for $Address"
}
