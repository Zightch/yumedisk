param(
    [Parameter(Mandatory = $true)][string]$TraceDirectory,
    [Parameter(Mandatory = $true)][string]$OutputPath
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$events = New-Object System.Collections.Generic.List[object]
Get-ChildItem -Path $TraceDirectory -Filter *.ndjson -File | ForEach-Object {
    foreach ($line in [System.IO.File]::ReadLines($_.FullName)) {
        if ([string]::IsNullOrWhiteSpace($line)) {
            continue
        }
        $events.Add(($line | ConvertFrom-Json))
    }
}

$ordered = $events | Sort-Object ts_unix_ns
$lines = foreach ($event in $ordered) {
    $event | ConvertTo-Json -Compress
}
[System.IO.File]::WriteAllLines($OutputPath, $lines, [System.Text.UTF8Encoding]::new($false))
