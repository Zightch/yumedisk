# Create/reuse a code-signing cert in CurrentUser\My and export only the public .cer.
# Private key stays in the Windows certificate store (no .key file).
# Packaging flow: windows/YumeDiskCert/README.md

param(
    [string]$OutputDir = $PSScriptRoot,
    [string]$SubjectName = 'CN=YumeDisk Driver Certificate',
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

if (-not (Get-Command New-SelfSignedCertificate -ErrorAction SilentlyContinue)) {
    Import-Module PKI -ErrorAction Stop
}

function Normalize-SubjectName {
    param([string]$RawSubjectName)

    if ([string]::IsNullOrWhiteSpace($RawSubjectName)) {
        throw 'SubjectName is required.'
    }

    if ($RawSubjectName.StartsWith('CN=', [System.StringComparison]::OrdinalIgnoreCase)) {
        return $RawSubjectName
    }

    return 'CN=' + $RawSubjectName
}

function Get-CertificateFromCurrentUserMy {
    param([string]$SubjectName)

    $store = [System.Security.Cryptography.X509Certificates.X509Store]::new(
        [System.Security.Cryptography.X509Certificates.StoreName]::My,
        [System.Security.Cryptography.X509Certificates.StoreLocation]::CurrentUser)
    $store.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadOnly)
    try {
        return $store.Certificates |
            Where-Object {
                $_.HasPrivateKey -and
                $_.Subject -eq $SubjectName
            } |
            Sort-Object NotAfter -Descending |
            Select-Object -First 1
    } finally {
        $store.Close()
    }
}

function Remove-CertificatesFromCurrentUserMy {
    param([string]$SubjectName)

    $store = [System.Security.Cryptography.X509Certificates.X509Store]::new(
        [System.Security.Cryptography.X509Certificates.StoreName]::My,
        [System.Security.Cryptography.X509Certificates.StoreLocation]::CurrentUser)
    $store.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
    try {
        $matches = @($store.Certificates | Where-Object { $_.Subject -eq $SubjectName })
        foreach ($item in $matches) {
            $store.Remove($item)
        }
    } finally {
        $store.Close()
    }
}

$subjectName = Normalize-SubjectName -RawSubjectName $SubjectName
$outputDirectory = [System.IO.Path]::GetFullPath($OutputDir)
New-Item -ItemType Directory -Force -Path $outputDirectory | Out-Null

$cerPath = Join-Path $outputDirectory 'YumeDiskDriver.cer'
$keyPath = Join-Path $outputDirectory 'YumeDiskDriver.key'

$existing = Get-CertificateFromCurrentUserMy -SubjectName $subjectName
if ($null -ne $existing -and -not $Force) {
    if (-not (Test-Path -LiteralPath $cerPath -PathType Leaf)) {
        [System.IO.File]::WriteAllBytes(
            $cerPath,
            $existing.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Cert))
    }

    Write-Host "Reusing certificate in CurrentUser\\My: $subjectName"
    Write-Host "Exported public certificate: $cerPath"
    Write-Host ("Thumbprint: " + ($existing.Thumbprint -replace '\s', '').ToUpperInvariant())
    Write-Host 'Private key remains in the Windows certificate store (not written to .key).'
    if (Test-Path -LiteralPath $keyPath) {
        Write-Host "Note: leftover file exists and is unused: $keyPath"
    }
    return
}

if ($Force) {
    Remove-CertificatesFromCurrentUserMy -SubjectName $subjectName
    Remove-Item -LiteralPath $cerPath -Force -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $keyPath -Force -ErrorAction SilentlyContinue
}

$certificate = New-SelfSignedCertificate `
    -Type CodeSigningCert `
    -Subject $subjectName `
    -FriendlyName 'YumeDisk Driver Certificate' `
    -CertStoreLocation 'Cert:\CurrentUser\My' `
    -HashAlgorithm 'SHA256' `
    -KeyAlgorithm 'RSA' `
    -KeyLength 4096 `
    -KeyExportPolicy Exportable `
    -NotAfter (Get-Date).AddYears(10)

$thumbprint = ($certificate.Thumbprint -replace '\s', '').ToUpperInvariant()

[System.IO.File]::WriteAllBytes(
    $cerPath,
    $certificate.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Cert))

# File-based private key is intentionally not produced. Signing uses CurrentUser\My.
if (Test-Path -LiteralPath $keyPath) {
    Remove-Item -LiteralPath $keyPath -Force -ErrorAction SilentlyContinue
}

Write-Host "Created certificate in CurrentUser\\My: $subjectName"
Write-Host "Exported public certificate: $cerPath"
Write-Host "Thumbprint: $thumbprint"
Write-Host 'Private key remains in the Windows certificate store (system key).'
