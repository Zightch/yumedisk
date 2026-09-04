param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('SignBinary', 'FinalizePackage')]
    [string]$Action,

    [Parameter(Mandatory = $true)]
    [string]$SubjectName,

    [Parameter(Mandatory = $true)]
    [string]$CertPath,

    [Parameter(Mandatory = $true)]
    [string]$KeyPath,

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

    # Driver builds run after WDK test-sign, so an embedded signature is expected.
    & $SignToolPath remove /s $Path
    if ($LASTEXITCODE -ne 0) {
        throw "signtool remove failed for $Path with exit code $LASTEXITCODE."
    }
}

function Read-DerLength {
    param(
        [byte[]]$Data,
        [ref]$Offset
    )

    $first = $Data[$Offset.Value]
    $Offset.Value++
    if ($first -lt 0x80) {
        return [int]$first
    }

    $count = $first -band 0x7F
    if ($count -lt 1 -or $count -gt 4) {
        throw 'Unsupported DER length encoding.'
    }

    $length = 0
    for ($index = 0; $index -lt $count; $index++) {
        $length = ($length -shl 8) -bor $Data[$Offset.Value]
        $Offset.Value++
    }
    return $length
}

function Read-DerIntegerBytes {
    param(
        [byte[]]$Data,
        [ref]$Offset
    )

    if ($Data[$Offset.Value] -ne 0x02) {
        throw 'Expected DER INTEGER.'
    }
    $Offset.Value++
    $length = Read-DerLength -Data $Data -Offset $Offset
    if ($length -lt 1) {
        throw 'Invalid DER INTEGER length.'
    }

    $start = $Offset.Value
    $Offset.Value += $length
    $sliceStart = $start
    while (($sliceStart -lt $Offset.Value - 1) -and ($Data[$sliceStart] -eq 0x00)) {
        $sliceStart++
    }

    $bytes = New-Object byte[] ($Offset.Value - $sliceStart)
    [System.Buffer]::BlockCopy($Data, $sliceStart, $bytes, 0, $bytes.Length)
    return $bytes
}

function ConvertFrom-Pem {
    param(
        [string]$PemText,
        [string]$Label
    )

    $begin = "-----BEGIN $Label-----"
    $end = "-----END $Label-----"
    $startIndex = $PemText.IndexOf($begin, [System.StringComparison]::Ordinal)
    if ($startIndex -lt 0) {
        throw "PEM label not found: $Label"
    }
    $startIndex += $begin.Length
    $endIndex = $PemText.IndexOf($end, $startIndex, [System.StringComparison]::Ordinal)
    if ($endIndex -lt 0) {
        throw "PEM end label not found: $Label"
    }

    $body = $PemText.Substring($startIndex, $endIndex - $startIndex)
    $body = ($body -replace '\s', '')
    return [System.Convert]::FromBase64String($body)
}

function ConvertFrom-RsaPrivateKeyDer {
    param([byte[]]$Data)

    $offset = 0
    if ($Data[$offset] -ne 0x30) {
        throw 'Expected DER SEQUENCE for RSA private key.'
    }
    $offset++
    $null = Read-DerLength -Data $Data -Offset ([ref]$offset)

    $null = Read-DerIntegerBytes -Data $Data -Offset ([ref]$offset)
    $parameters = New-Object System.Security.Cryptography.RSAParameters
    $parameters.Modulus = Read-DerIntegerBytes -Data $Data -Offset ([ref]$offset)
    $parameters.Exponent = Read-DerIntegerBytes -Data $Data -Offset ([ref]$offset)
    $parameters.D = Read-DerIntegerBytes -Data $Data -Offset ([ref]$offset)
    $parameters.P = Read-DerIntegerBytes -Data $Data -Offset ([ref]$offset)
    $parameters.Q = Read-DerIntegerBytes -Data $Data -Offset ([ref]$offset)
    $parameters.DP = Read-DerIntegerBytes -Data $Data -Offset ([ref]$offset)
    $parameters.DQ = Read-DerIntegerBytes -Data $Data -Offset ([ref]$offset)
    $parameters.InverseQ = Read-DerIntegerBytes -Data $Data -Offset ([ref]$offset)
    return $parameters
}

function Get-SigningCertificateFromFiles {
    param(
        [string]$CertificatePath,
        [string]$PrivateKeyPath,
        [string]$ExpectedSubjectName
    )

    if (-not (Test-Path -LiteralPath $CertificatePath -PathType Leaf)) {
        throw "Certificate file not found: $CertificatePath. Run windows/YumeDiskCert/driver/New-YumeDiskDriverCert.ps1 first."
    }
    if (-not (Test-Path -LiteralPath $PrivateKeyPath -PathType Leaf)) {
        throw "Private key file not found: $PrivateKeyPath. Run windows/YumeDiskCert/driver/New-YumeDiskDriverCert.ps1 first."
    }

    $certificateBytes = [System.IO.File]::ReadAllBytes($CertificatePath)
    $publicCertificate = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new($certificateBytes)
    $actualSubject = $publicCertificate.Subject
    if (-not $actualSubject.Equals($ExpectedSubjectName, [System.StringComparison]::OrdinalIgnoreCase)) {
        $publicCertificate.Dispose()
        throw "Certificate subject '$actualSubject' does not match expected '$ExpectedSubjectName'."
    }

    $pemText = [System.IO.File]::ReadAllText($PrivateKeyPath)
    $privateKeyDer = ConvertFrom-Pem -PemText $pemText -Label 'RSA PRIVATE KEY'
    $parameters = ConvertFrom-RsaPrivateKeyDer -Data $privateKeyDer

    $rsa = [System.Security.Cryptography.RSA]::Create()
    $rsa.ImportParameters($parameters)
    $certificate = [System.Security.Cryptography.X509Certificates.RSACertificateExtensions]::CopyWithPrivateKey(
        $publicCertificate,
        $rsa)
    $publicCertificate.Dispose()
    return $certificate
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

    # Avoid ConvertTo-SecureString: MSBuild-hosted PowerShell may fail to load
    # Microsoft.PowerShell.Security. The string Export overload is enough here.
    $password = [Guid]::NewGuid().ToString('N')
    $tempPfxPath = [System.IO.Path]::Combine(
        [System.IO.Path]::GetTempPath(),
        ('YumeDiskSign-' + [Guid]::NewGuid().ToString('N') + '.pfx'))

    try {
        $pfxBytes = $Certificate.Export(
            [System.Security.Cryptography.X509Certificates.X509ContentType]::Pfx,
            $password)
        [System.IO.File]::WriteAllBytes($tempPfxPath, $pfxBytes)

        & $SignToolPath sign /ph /fd sha256 /f $tempPfxPath /p $password $Path
        if ($LASTEXITCODE -ne 0) {
            throw "signtool failed for $Path with exit code $LASTEXITCODE."
        }
    }
    finally {
        if (Test-Path -LiteralPath $tempPfxPath) {
            Remove-Item -LiteralPath $tempPfxPath -Force -ErrorAction SilentlyContinue
        }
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
$certificate = Get-SigningCertificateFromFiles `
    -CertificatePath $CertPath `
    -PrivateKeyPath $KeyPath `
    -ExpectedSubjectName $expectedSubjectName
$signToolPath = Get-SignToolPath

try {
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

            $catalogPath = Get-SinglePackageFile -DirectoryPath $PackageDir -Filter '*.cat'
            Sign-FileWithCertificate `
                -SignToolPath $signToolPath `
                -Certificate $certificate `
                -Path $catalogPath `
                -RemoveExistingSignature $false
        }
    }
}
finally {
    $certificate.Dispose()
}
