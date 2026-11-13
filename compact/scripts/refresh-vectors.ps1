$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
$rustDir = Join-Path $root 'rust'
$goDir = Join-Path $root 'go'

$versions = @(
    @{ Directory = 'vectors\v1'; Version = 1 },
    @{ Directory = 'vectors\v2'; Version = 2 }
)

foreach ($item in $versions) {
    $vectorDir = Join-Path $root $item.Directory

    Push-Location $rustDir
    try {
        cargo run --release --features bench --bin compact-vectors -- --out $vectorDir --version $item.Version
    }
    finally {
        Pop-Location
    }

    Push-Location $goDir
    try {
        go run ./cmd/compact-vectors --vectors $vectorDir --version $item.Version
    }
    finally {
        Pop-Location
    }

    Write-Host "vectors refreshed: $vectorDir"
}
