# Local WDK post-build signing for SCSI/KMDF development builds.
# Uses the code-signing cert in CurrentUser\My (created by YumeDiskCert).
# Release packaging is different: vendor-signed .sys + Inf2Cat + sign .cat only
# (see windows/YumeDiskCert/README.md and windows/setup/build.ps1).

param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('SignBinary', 'FinalizePackage')]
    [string]$Action,

    [Parameter(Mandatory = $true)]
    [string]$SubjectName,

    [Parameter(Mandatory = $true)]
    [string]$CertPath,

    [string]$FilePath,
    [string]$PackageDir
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

if (-not [string]::IsNullOrWhiteSpace($PackageDir)) {
    $PackageDir = [System.IO.Path]::GetFullPath($PackageDir)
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

function Normalize-Thumbprint {
    param([string]$Thumbprint)

    if ([string]::IsNullOrWhiteSpace($Thumbprint)) {
        return ''
    }

    return ($Thumbprint -replace '\s', '').ToUpperInvariant()
}

function Get-SignToolPath {
    $candidates = @(
        'C:\Windows Kits\10\bin\*\x64\signtool.exe',
        'C:\Program Files (x86)\Windows Kits\10\bin\*\x64\signtool.exe'
    )

    foreach ($pattern in $candidates) {
        $match = Get-ChildItem -Path $pattern -ErrorAction SilentlyContinue |
            Sort-Object FullName -Descending |
            Select-Object -First 1
        if ($null -ne $match) {
            return $match.FullName
        }
    }

    $command = Get-Command signtool.exe -ErrorAction SilentlyContinue
    if ($null -ne $command) {
        return $command.Source
    }

    throw 'Unable to locate signtool.exe.'
}

function Remove-EmbeddedSignatureIfPresent {
    param(
        [string]$SignToolPath,
        [string]$Path
    )

    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "File not found: $Path"
    }

    # Driver builds normally arrive already test-signed by WDK.
    # If remove fails (e.g. unsigned PE), continue and let sign report real errors.
    & $SignToolPath remove /s $Path 2>$null | Out-Null
    if ($LASTEXITCODE -ne 0) {
        Write-Verbose "signtool remove skipped/failed for $Path with exit code $LASTEXITCODE."
    }
}

function Get-SigningCertificateFromStore {
    param(
        [string]$ExpectedSubjectName,
        [string]$CertificatePath
    )

    if (-not (Test-Path -LiteralPath $CertificatePath -PathType Leaf)) {
        throw "Certificate file not found: $CertificatePath. Run windows/YumeDiskCert/driver/New-YumeDiskDriverCert.ps1 first."
    }

    $publicCertificate = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new(
        [System.IO.File]::ReadAllBytes($CertificatePath))
    $expectedThumbprint = Normalize-Thumbprint $publicCertificate.Thumbprint
    $publicCertificate.Dispose()

    $store = [System.Security.Cryptography.X509Certificates.X509Store]::new(
        [System.Security.Cryptography.X509Certificates.StoreName]::My,
        [System.Security.Cryptography.X509Certificates.StoreLocation]::CurrentUser)
    $store.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadOnly)
    try {
        $certificate = $store.Certificates |
            Where-Object {
                $_.HasPrivateKey -and
                $_.Subject -eq $ExpectedSubjectName -and
                (Normalize-Thumbprint $_.Thumbprint) -eq $expectedThumbprint
            } |
            Sort-Object NotAfter -Descending |
            Select-Object -First 1

        if ($null -eq $certificate) {
            throw "Signing certificate not found in CurrentUser\\My for '$ExpectedSubjectName' (thumbprint $expectedThumbprint). Run windows/YumeDiskCert/driver/New-YumeDiskDriverCert.ps1 first."
        }

        return $certificate
    } finally {
        $store.Close()
    }
}

function Sign-FileWithCertificate {
    param(
        [string]$SignToolPath,
        [System.Security.Cryptography.X509Certificates.X509Certificate2]$Certificate,
        [string]$Path,
        [bool]$RemoveExistingSignature
    )

    if ([string]::IsNullOrWhiteSpace($Path)) {
        throw 'A file path is required for signing.'
    }
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "File not found: $Path"
    }

    if ($RemoveExistingSignature) {
        Remove-EmbeddedSignatureIfPresent -SignToolPath $SignToolPath -Path $Path
    }

    $thumbprint = Normalize-Thumbprint $Certificate.Thumbprint
    & $SignToolPath sign /ph /fd sha256 /sha1 $thumbprint $Path
    if ($LASTEXITCODE -ne 0) {
        throw "signtool failed for $Path with exit code $LASTEXITCODE."
    }
}

function Get-SinglePackageFile {
    param(
        [string]$DirectoryPath,
        [string]$Filter
    )

    if ([string]::IsNullOrWhiteSpace($DirectoryPath)) {
        throw 'A package directory is required.'
    }
    if (-not (Test-Path -LiteralPath $DirectoryPath -PathType Container)) {
        throw "Package directory not found: $DirectoryPath"
    }

    $files = @(Get-ChildItem -LiteralPath $DirectoryPath -Filter $Filter -File)
    if ($files.Count -eq 0) {
        throw "No files matching $Filter were found in $DirectoryPath"
    }
    if ($files.Count -gt 1) {
        throw "Multiple files matching $Filter were found in $DirectoryPath"
    }

    return $files[0].FullName
}

$expectedSubjectName = Normalize-SubjectName -RawSubjectName $SubjectName
$certificate = Get-SigningCertificateFromStore `
    -ExpectedSubjectName $expectedSubjectName `
    -CertificatePath $CertPath
$signToolPath = Get-SignToolPath

switch ($Action) {
    'SignBinary' {
        Sign-FileWithCertificate `
            -SignToolPath $signToolPath `
            -Certificate $certificate `
            -Path $FilePath `
            -RemoveExistingSignature $true
    }

    'FinalizePackage' {
        if ([string]::IsNullOrWhiteSpace($PackageDir)) {
            throw 'A package directory is required for FinalizePackage.'
        }

        $packageBinaryPath = Join-Path $PackageDir ([System.IO.Path]::GetFileName($FilePath))
        if (-not (Test-Path -LiteralPath $packageBinaryPath -PathType Leaf)) {
            throw "Packaged driver binary not found: $packageBinaryPath"
        }

        # A package can carry more than one INF; sign every catalog it produced.
        $catalogPaths = @(Get-ChildItem -LiteralPath $PackageDir -Filter '*.cat' -File)
        if ($catalogPaths.Count -eq 0) {
            throw "No catalog files were found in $PackageDir"
        }
        foreach ($catalog in $catalogPaths) {
            Sign-FileWithCertificate `
                -SignToolPath $signToolPath `
                -Certificate $certificate `
                -Path $catalog.FullName `
                -RemoveExistingSignature $false
        }
    }
}
