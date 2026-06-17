param(
    [int]$DurationSeconds = 20,
    [int]$ReadWorkers = 8,
    [int]$WriteWorkers = 8,
    [int]$DescribeIntervalMs = 1500,
    [int]$ChunkBytes = 61440
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$wholeScript = Join-Path $PSScriptRoot "..\..\whole\run.ps1"
$gatewayScript = Join-Path $PSScriptRoot "..\..\gateway-storer\run.ps1"

& $wholeScript `
    -DurationSeconds $DurationSeconds `
    -ReadWorkers $ReadWorkers `
    -WriteWorkers $WriteWorkers `
    -DescribeIntervalMs $DescribeIntervalMs `
    -ChunkBytes $ChunkBytes

& $gatewayScript `
    -DurationSeconds $DurationSeconds `
    -ReadWorkers $ReadWorkers `
    -WriteWorkers $WriteWorkers `
    -DescribeIntervalMs $DescribeIntervalMs `
    -ChunkBytes $ChunkBytes
