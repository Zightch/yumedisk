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

function ConvertTo-DerLength {
    param([int]$Length)

    if ($Length -lt 0x80) {
        return ,([byte[]]@([byte]$Length))
    }
    if ($Length -le 0xFF) {
        return ,([byte[]]@(0x81, [byte]$Length))
    }
    if ($Length -le 0xFFFF) {
        return ,([byte[]]@(
            0x82,
            [byte](($Length -shr 8) -band 0xFF),
            [byte]($Length -band 0xFF)
        ))
    }

    throw "DER length too large: $Length"
}

function ConvertTo-DerInteger {
    param([byte[]]$Value)

    $start = 0
    while ($start -lt $Value.Length - 1 -and $Value[$start] -eq 0) {
        $start++
    }

    $needLeadingZero = (($Value[$start] -band 0x80) -ne 0)
    $contentLength = ($Value.Length - $start) + $(if ($needLeadingZero) { 1 } else { 0 })
    $lengthBytes = ConvertTo-DerLength $contentLength
    $buffer = New-Object byte[] (1 + $lengthBytes.Length + $contentLength)
    $offset = 0
    $buffer[$offset++] = 0x02
    foreach ($lengthByte in $lengthBytes) {
        $buffer[$offset++] = $lengthByte
    }
    if ($needLeadingZero) {
        $buffer[$offset++] = 0x00
    }
    [System.Buffer]::BlockCopy($Value, $start, $buffer, $offset, $Value.Length - $start)
    return ,$buffer
}

function ConvertTo-DerSequence {
    param([byte[][]]$Items)

    $total = 0
    foreach ($item in $Items) {
        $total += $item.Length
    }

    $lengthBytes = ConvertTo-DerLength $total
    $buffer = New-Object byte[] (1 + $lengthBytes.Length + $total)
    $offset = 0
    $buffer[$offset++] = 0x30
    foreach ($lengthByte in $lengthBytes) {
        $buffer[$offset++] = $lengthByte
    }
    foreach ($item in $Items) {
        [System.Buffer]::BlockCopy($item, 0, $buffer, $offset, $item.Length)
        $offset += $item.Length
    }
    return ,$buffer
}

function ConvertTo-RsaPrivateKeyDer {
    param([System.Security.Cryptography.RSAParameters]$Parameters)

    return ConvertTo-DerSequence -Items @(
        (ConvertTo-DerInteger -Value ([byte[]]@(0x00))),
        (ConvertTo-DerInteger -Value $Parameters.Modulus),
        (ConvertTo-DerInteger -Value $Parameters.Exponent),
        (ConvertTo-DerInteger -Value $Parameters.D),
        (ConvertTo-DerInteger -Value $Parameters.P),
        (ConvertTo-DerInteger -Value $Parameters.Q),
        (ConvertTo-DerInteger -Value $Parameters.DP),
        (ConvertTo-DerInteger -Value $Parameters.DQ),
        (ConvertTo-DerInteger -Value $Parameters.InverseQ)
    )
}

function ConvertTo-Pem {
    param(
        [byte[]]$Bytes,
        [string]$Label
    )

    $base64 = [System.Convert]::ToBase64String($Bytes)
    $lines = New-Object System.Collections.Generic.List[string]
    $lines.Add("-----BEGIN $Label-----") | Out-Null
    for ($index = 0; $index -lt $base64.Length; $index += 64) {
        $length = [Math]::Min(64, $base64.Length - $index)
        $lines.Add($base64.Substring($index, $length)) | Out-Null
    }
    $lines.Add("-----END $Label-----") | Out-Null
    return ($lines -join [Environment]::NewLine) + [Environment]::NewLine
}

function Remove-CertificateFromCurrentUserMy {
    param([System.Security.Cryptography.X509Certificates.X509Certificate2]$Certificate)

    $store = [System.Security.Cryptography.X509Certificates.X509Store]::new(
        [System.Security.Cryptography.X509Certificates.StoreName]::My,
        [System.Security.Cryptography.X509Certificates.StoreLocation]::CurrentUser)
    $store.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
    try {
        $store.Remove($Certificate)
    } finally {
        $store.Close()
    }
}

$subjectName = Normalize-SubjectName -RawSubjectName $SubjectName
$outputDirectory = [System.IO.Path]::GetFullPath($OutputDir)
New-Item -ItemType Directory -Force -Path $outputDirectory | Out-Null

$cerPath = Join-Path $outputDirectory 'YumeDiskDriver.cer'
$keyPath = Join-Path $outputDirectory 'YumeDiskDriver.key'

if ((Test-Path -LiteralPath $cerPath) -or (Test-Path -LiteralPath $keyPath)) {
    if (-not $Force) {
        throw "Certificate materials already exist under $outputDirectory. Re-run with -Force to overwrite."
    }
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

$thumbprint = ''
try {
    $thumbprint = ($certificate.Thumbprint -replace '\s', '').ToUpperInvariant()
    $rsa = [System.Security.Cryptography.X509Certificates.RSACertificateExtensions]::GetRSAPrivateKey($certificate)
    if ($null -eq $rsa) {
        throw 'Unable to access the certificate private key for export.'
    }

    $parameters = $rsa.ExportParameters($true)
    $privateKeyDer = ConvertTo-RsaPrivateKeyDer -Parameters $parameters
    $privateKeyPem = ConvertTo-Pem -Bytes $privateKeyDer -Label 'RSA PRIVATE KEY'

    [System.IO.File]::WriteAllBytes(
        $cerPath,
        $certificate.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Cert))
    [System.IO.File]::WriteAllText($keyPath, $privateKeyPem)
}
finally {
    Remove-CertificateFromCurrentUserMy -Certificate $certificate
    $certificate.Dispose()
}

Write-Host "Created certificate: $cerPath"
Write-Host "Created private key: $keyPath"
Write-Host "Subject: $subjectName"
Write-Host "Thumbprint: $thumbprint"
