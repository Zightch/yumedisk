$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
$rustDir = Join-Path $root 'rust'
$goDir = Join-Path $root 'go'
$vectorDir = Join-Path $root 'vectors\v1'

Push-Location $rustDir
try {
    cargo run --release --features bench --bin compact-vectors -- --out $vectorDir
}
finally {
    Pop-Location
}

Push-Location $goDir
try {
    go run ./cmd/compact-vectors --vectors $vectorDir
}
finally {
    Pop-Location
}

Write-Host "vectors refreshed: $vectorDir"
