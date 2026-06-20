param(
    [string]$SessionPath,
    [string]$OutputDir = ".",
    [string[]]$CallId,
    [int]$Latest = 0,
    [string[]]$Names,
    [switch]$Force
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

function Get-LatestSessionPath {
    $root = Join-Path $HOME ".codex\sessions"
    $latest = Get-ChildItem -Path $root -Recurse -Filter *.jsonl |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1

    if (-not $latest) {
        throw "No Codex session JSONL files found under $root"
    }

    return $latest.FullName
}

function Get-ImageGenerationEvents {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    $events = New-Object System.Collections.Generic.List[object]

    foreach ($line in Get-Content -LiteralPath $Path) {
        if ($line -notmatch '"type":"event_msg"') {
            continue
        }

        try {
            $entry = $line | ConvertFrom-Json -Depth 10
        }
        catch {
            continue
        }

        if ($entry.payload.type -ne "image_generation_end") {
            continue
        }

        if (-not $entry.payload.result) {
            continue
        }

        $events.Add([pscustomobject]@{
                CallId = [string]$entry.payload.call_id
                Prompt = [string]$entry.payload.revised_prompt
                Result = [string]$entry.payload.result
            })
    }

    return $events
}

function Normalize-FileName {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Name
    )

    $leaf = Split-Path -Path $Name -Leaf
    if ([string]::IsNullOrWhiteSpace($leaf)) {
        throw "Invalid output file name: '$Name'"
    }

    if (-not [System.IO.Path]::HasExtension($leaf)) {
        return "$leaf.png"
    }

    return $leaf
}

if (-not $SessionPath) {
    $SessionPath = Get-LatestSessionPath
}

$SessionPath = [System.IO.Path]::GetFullPath($SessionPath)
$OutputDir = [System.IO.Path]::GetFullPath($OutputDir)

$events = Get-ImageGenerationEvents -Path $SessionPath

if (-not $events.Count) {
    throw "No image_generation_end events with PNG payloads were found in $SessionPath"
}

if ($CallId -and $Latest -gt 0) {
    throw "Use either -CallId or -Latest, not both."
}

if ($CallId) {
    $selected = foreach ($id in $CallId) {
        $match = $events | Where-Object { $_.CallId -eq $id } | Select-Object -Last 1
        if (-not $match) {
            throw "CallId not found in session: $id"
        }

        $match
    }
}
elseif ($Latest -gt 0) {
    $selected = $events | Select-Object -Last $Latest
}
else {
    $selected = $events
}

if ($Names -and $Names.Count -ne @($selected).Count) {
    throw "The number of -Names entries must match the number of selected images."
}

New-Item -ItemType Directory -Path $OutputDir -Force | Out-Null

$index = 0
foreach ($item in $selected) {
    if ($Names) {
        $fileName = Normalize-FileName -Name $Names[$index]
    }
    else {
        $fileName = "{0:D2}-{1}.png" -f ($index + 1), $item.CallId
    }

    $destination = Join-Path $OutputDir $fileName

    if ((Test-Path -LiteralPath $destination) -and -not $Force) {
        throw "File already exists: $destination. Re-run with -Force to overwrite."
    }

    $bytes = [Convert]::FromBase64String($item.Result)
    [System.IO.File]::WriteAllBytes($destination, $bytes)

    [pscustomobject]@{
        CallId = $item.CallId
        File = $destination
        Prompt = $item.Prompt
    }

    $index++
}
