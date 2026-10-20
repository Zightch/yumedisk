param(
    [switch]$SkipInno,
    [switch]$SkipHelperBuild,
    [string]$Configuration = 'Release',
    [string]$Platform = 'x64',
    # Empty => read windows/setup/version.txt (gitignored). Explicit -Version still wins.
    [string]$Version = ''
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$setupRoot = $PSScriptRoot
$windowsRoot = Split-Path -Parent $setupRoot

# Final packaging rule:
# 1) System-store code-signing cert -> export YumeDiskDriver.cer only (private key stays in CurrentUser\My)
# 2) Place already-trusted/vendor-signed .sys under setup/sys
# 3) Assemble package from Release INF + signed sys, Inf2Cat, then sign .cat with the store cert
# 4) Do NOT re-sign the vendor-signed .sys

function Get-SetupVersion {
    param([string]$ExplicitVersion)

    if (-not [string]::IsNullOrWhiteSpace($ExplicitVersion)) {
        return $ExplicitVersion.Trim()
    }

    $versionFile = Join-Path $setupRoot 'version.txt'
    if (-not (Test-Path -LiteralPath $versionFile -PathType Leaf)) {
        throw @"
Version file not found: $versionFile
Copy version.example.txt to version.txt and set the release version (gitignored).
Or pass -Version <value>.
"@
    }

    $lines = Get-Content -LiteralPath $versionFile | ForEach-Object { $_.Trim() } |
        Where-Object { $_ -ne '' -and -not $_.StartsWith('#') }
    if ($lines.Count -lt 1 -or [string]::IsNullOrWhiteSpace($lines[0])) {
        throw "Version file is empty: $versionFile"
    }

    $value = [string]$lines[0]
    if ($value -match '[\\/:*?"<>|]') {
        throw "Version contains invalid filename characters: $value"
    }
    return $value
}

function Get-DriverComponentVersion {
    # The installer compares the installed driver's component version with the
    # version this package carries. Both come from the shared protocol header,
    # so the check cannot drift from the drivers.
    $protoPath = Join-Path $windowsRoot 'shared\yumedisk_proto.h'
    if (-not (Test-Path -LiteralPath $protoPath -PathType Leaf)) {
        throw "Shared protocol header not found: $protoPath"
    }

    $text = Get-Content -LiteralPath $protoPath -Raw
    $pattern = 'YUMEDISK_COMPONENT_VERSION_BE\s+YUMEDISK_VERSION_BE\(\s*(\d+)u?\s*,\s*(\d+)u?\s*,\s*(\d+)u?\s*,\s*(\d+)u?\s*\)'
    if ($text -notmatch $pattern) {
        throw "Cannot parse YUMEDISK_COMPONENT_VERSION_BE from $protoPath"
    }

    return "$($Matches[1]).$($Matches[2]).$($Matches[3]).$($Matches[4])"
}

function Resolve-ExistingPath {
    param([string]$Path, [string]$Label)
    if (-not (Test-Path -LiteralPath $Path)) {
        throw "$Label not found: $Path"
    }
    return (Resolve-Path -LiteralPath $Path).Path
}

function Get-IsccPath {
    $command = Get-Command iscc.exe -ErrorAction SilentlyContinue
    if ($null -ne $command) {
        return $command.Source
    }

    $candidates = @(
        'C:\opt\Inno Setup 6\ISCC.exe',
        "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe",
        "${env:ProgramFiles}\Inno Setup 6\ISCC.exe",
        "${env:LocalAppData}\Programs\Inno Setup 6\ISCC.exe"
    )
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate) {
            return $candidate
        }
    }
    return $null
}

function Get-Inf2CatPath {
    $matches = @(Get-ChildItem -Path @(
            'C:\Windows Kits\10\bin\*\x86\Inf2Cat.exe',
            'C:\Program Files (x86)\Windows Kits\10\bin\*\x86\Inf2Cat.exe'
        ) -ErrorAction SilentlyContinue | Sort-Object FullName -Descending)
    if ($matches.Count -eq 0) {
        throw 'Inf2Cat.exe not found under Windows Kits 10 bin.'
    }
    return $matches[0].FullName
}

function Get-SignToolPath {
    $matches = @(Get-ChildItem -Path @(
            'C:\Windows Kits\10\bin\*\x64\signtool.exe',
            'C:\Program Files (x86)\Windows Kits\10\bin\*\x64\signtool.exe'
        ) -ErrorAction SilentlyContinue | Sort-Object FullName -Descending)
    if ($matches.Count -eq 0) {
        throw 'signtool.exe not found under Windows Kits 10 bin.'
    }
    return $matches[0].FullName
}

function Get-CertificateThumbprintFromCer {
    param([string]$CerPath)

    $cert = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new(
        [System.IO.File]::ReadAllBytes($CerPath))
    try {
        return ($cert.Thumbprint -replace '\s', '').ToUpperInvariant()
    } finally {
        $cert.Dispose()
    }
}

function Assert-StorePrivateKeyPresent {
    param(
        [string]$Thumbprint,
        [string]$SubjectName = 'CN=YumeDisk Driver Certificate'
    )

    $store = [System.Security.Cryptography.X509Certificates.X509Store]::new(
        [System.Security.Cryptography.X509Certificates.StoreName]::My,
        [System.Security.Cryptography.X509Certificates.StoreLocation]::CurrentUser)
    $store.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadOnly)
    try {
        $hit = $store.Certificates |
            Where-Object {
                $_.HasPrivateKey -and
                (($_.Thumbprint -replace '\s', '').ToUpperInvariant()) -eq $Thumbprint
            } |
            Select-Object -First 1
        if ($null -eq $hit) {
            throw "Private key for thumbprint $Thumbprint ($SubjectName) not found in CurrentUser\My. Run windows/YumeDiskCert/driver/New-YumeDiskDriverCert.ps1 first."
        }
    } finally {
        $store.Close()
    }
}

function Invoke-HelperBuild {
    $helperSource = Join-Path $setupRoot 'helper'
    $helperBuild = Join-Path $setupRoot 'output\helper-build'
    New-Item -ItemType Directory -Force -Path $helperBuild | Out-Null

    $cmake = Get-Command cmake.exe -ErrorAction SilentlyContinue
    if ($null -eq $cmake) {
        throw 'cmake.exe not found in PATH; cannot build setup-helper.'
    }

    & $cmake.Source -S $helperSource -B $helperBuild -G Ninja -DCMAKE_BUILD_TYPE=MinSizeRel
    if ($LASTEXITCODE -ne 0) {
        throw "CMake configure for setup-helper failed with exit code $LASTEXITCODE."
    }
    & $cmake.Source --build $helperBuild --target setup-helper
    if ($LASTEXITCODE -ne 0) {
        throw "CMake build for setup-helper failed with exit code $LASTEXITCODE."
    }

    $built = @(
        (Join-Path $helperBuild 'setup-helper.exe'),
        (Join-Path $helperBuild 'MinSizeRel\setup-helper.exe'),
        (Join-Path $helperBuild 'Release\setup-helper.exe')
    ) | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1

    if ($null -eq $built) {
        throw 'setup-helper.exe was not produced by the helper build.'
    }

    Copy-Item -LiteralPath $built -Destination (Join-Path $setupRoot 'output\setup-helper.exe') -Force
}

function Copy-DriverPackageSkeleton {
    param(
        [string]$SourcePackageDir,
        [string]$DestinationPackageDir,
        [string]$ReplacementSysPath,
        [string]$PackageName
    )

    if (-not (Test-Path -LiteralPath $SourcePackageDir -PathType Container)) {
        throw "Release package directory not found for ${PackageName}: $SourcePackageDir"
    }
    if (-not (Test-Path -LiteralPath $ReplacementSysPath -PathType Leaf)) {
        throw "Signed sys missing for ${PackageName}. Place it at: $ReplacementSysPath"
    }

    New-Item -ItemType Directory -Force -Path $DestinationPackageDir | Out-Null
    Get-ChildItem -LiteralPath $SourcePackageDir -Force | ForEach-Object {
        Copy-Item -LiteralPath $_.FullName -Destination $DestinationPackageDir -Recurse -Force
    }

    # Release build cats/sys are not the packaging truth. Keep INF (+ any extras),
    # then force the vendor-signed sys and regenerate catalogs.
    Get-ChildItem -LiteralPath $DestinationPackageDir -Filter '*.cat' -ErrorAction SilentlyContinue |
        Remove-Item -Force
    Get-ChildItem -LiteralPath $DestinationPackageDir -Filter '*.cer' -ErrorAction SilentlyContinue |
        Remove-Item -Force

    $targetSys = Join-Path $DestinationPackageDir ($PackageName + '.sys')
    Copy-Item -LiteralPath $ReplacementSysPath -Destination $targetSys -Force
    if (-not (Test-Path -LiteralPath $targetSys -PathType Leaf)) {
        throw "Failed to place $PackageName.sys into $DestinationPackageDir"
    }
}

function Invoke-Inf2Cat {
    param([string]$PackageDir)

    $inf2cat = Get-Inf2CatPath
    $osList = '10_X64,10_AU_X64,10_RS2_X64,10_RS3_X64,10_RS4_X64,10_RS5_X64,10_19H1_X64,10_VB_X64,10_CO_X64,10_NI_X64,10_GE_X64'
    Write-Host "==> Inf2Cat $PackageDir"
    & $inf2cat "/driver:$PackageDir" "/os:$osList" /verbose
    if ($LASTEXITCODE -ne 0) {
        throw "Inf2Cat failed for $PackageDir with exit code $LASTEXITCODE."
    }

    $cats = @(Get-ChildItem -LiteralPath $PackageDir -Filter '*.cat' -File)
    if ($cats.Count -ne 1) {
        throw "Expected exactly one .cat after Inf2Cat in $PackageDir, found $($cats.Count)."
    }
}

function Sign-CatalogWithStoreCertificate {
    param(
        [string]$PackageDir,
        [string]$Thumbprint
    )

    $signtool = Get-SignToolPath
    $cat = @(Get-ChildItem -LiteralPath $PackageDir -Filter '*.cat' -File)
    if ($cat.Count -ne 1) {
        throw "Expected exactly one .cat to sign in $PackageDir."
    }

    Write-Host "==> Sign catalog $($cat[0].Name) with store cert $Thumbprint"
    & $signtool sign /ph /fd sha256 /sha1 $Thumbprint $cat[0].FullName
    if ($LASTEXITCODE -ne 0) {
        throw "signtool failed for $($cat[0].FullName) with exit code $LASTEXITCODE."
    }
}

$Version = Get-SetupVersion -ExplicitVersion $Version
Write-Host "==> Setup version: $Version"

$DriverComponentVersion = Get-DriverComponentVersion
Write-Host "==> Driver component version: $DriverComponentVersion"

Write-Host '==> Preparing output directories'
$outputRoot = Join-Path $setupRoot 'output'
$driversRoot = Join-Path $outputRoot 'drivers'
if (Test-Path -LiteralPath $driversRoot) {
    Remove-Item -LiteralPath $driversRoot -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $driversRoot | Out-Null
New-Item -ItemType Directory -Force -Path $outputRoot | Out-Null

$cerPath = Resolve-ExistingPath `
    -Path (Join-Path $windowsRoot 'YumeDiskCert\driver\YumeDiskDriver.cer') `
    -Label 'YumeDiskDriver.cer'
$thumbprint = Get-CertificateThumbprintFromCer -CerPath $cerPath
Assert-StorePrivateKeyPresent -Thumbprint $thumbprint

$scsiSys = Resolve-ExistingPath `
    -Path (Join-Path $setupRoot 'sys\YumeDiskSCSI.sys') `
    -Label 'YumeDiskSCSI.sys'
$kmdfSys = Resolve-ExistingPath `
    -Path (Join-Path $setupRoot 'sys\YumeDiskKMDF.sys') `
    -Label 'YumeDiskKMDF.sys'

$scsiPackage = Join-Path $windowsRoot "YumeDiskSCSI\$Platform\$Configuration\YumeDiskSCSI"
$kmdfPackage = Join-Path $windowsRoot "YumeDiskKMDF\$Platform\$Configuration\YumeDiskKMDF"
$tauriExe = Resolve-ExistingPath `
    -Path (Join-Path $windowsRoot 'tauri-client\src-tauri\target\release\tauri-client.exe') `
    -Label 'tauri-client.exe'

Write-Host "==> Assembling drivers package-root at $driversRoot"
Copy-DriverPackageSkeleton `
    -SourcePackageDir $scsiPackage `
    -DestinationPackageDir (Join-Path $driversRoot 'YumeDiskSCSI') `
    -ReplacementSysPath $scsiSys `
    -PackageName 'YumeDiskSCSI'
Copy-DriverPackageSkeleton `
    -SourcePackageDir $kmdfPackage `
    -DestinationPackageDir (Join-Path $driversRoot 'YumeDiskKMDF') `
    -ReplacementSysPath $kmdfSys `
    -PackageName 'YumeDiskKMDF'

Invoke-Inf2Cat -PackageDir (Join-Path $driversRoot 'YumeDiskSCSI')
Invoke-Inf2Cat -PackageDir (Join-Path $driversRoot 'YumeDiskKMDF')
Sign-CatalogWithStoreCertificate -PackageDir (Join-Path $driversRoot 'YumeDiskSCSI') -Thumbprint $thumbprint
Sign-CatalogWithStoreCertificate -PackageDir (Join-Path $driversRoot 'YumeDiskKMDF') -Thumbprint $thumbprint

Copy-Item -LiteralPath $cerPath -Destination (Join-Path $driversRoot 'YumeDiskDriver.cer') -Force

Write-Host "==> Drivers package ready (use with: devtidy install --package-root `"$driversRoot`")"
Write-Host '    sys: vendor/trusted signed binaries from setup/sys (not re-signed)'
Write-Host '    cat: regenerated by Inf2Cat, signed with CurrentUser\My store cert'
Write-Host '    cer: package-root trust material for Root + TrustedPublisher'

if (-not $SkipHelperBuild) {
    Write-Host '==> Building setup-helper'
    Invoke-HelperBuild
} else {
    $null = Resolve-ExistingPath `
        -Path (Join-Path $outputRoot 'setup-helper.exe') `
        -Label 'setup-helper.exe'
}

if ($SkipInno) {
    Write-Host '==> SkipInno set; drivers/helper staging complete.'
    return
}

$iscc = Get-IsccPath
if ($null -eq $iscc) {
    throw 'ISCC.exe not found. Install Inno Setup 6, or re-run with -SkipInno.'
}

$webviewVendor = Join-Path $setupRoot 'vendor\MicrosoftEdgeWebView2RuntimeInstallerX64.exe'
$webviewDefine = 'HaveWebView2Installer=0'
if (Test-Path -LiteralPath $webviewVendor) {
    $webviewDefine = 'HaveWebView2Installer=1'
    Write-Host "==> Embedding WebView2 offline installer from $webviewVendor"
} else {
    Write-Host '==> WebView2 offline installer not found under vendor\; setup will require a preinstalled WebView2 runtime'
}

$issPath = Join-Path $setupRoot 'YumeDisk.iss'
Write-Host "==> Compiling Inno script $issPath"
& $iscc `
    "/DMyAppVersion=$Version" `
    "/DDriverComponentVersion=$DriverComponentVersion" `
    "/DTauriClientExe=$tauriExe" `
    "/DDriversRoot=$driversRoot" `
    "/DSetupHelperExe=$(Join-Path $outputRoot 'setup-helper.exe')" `
    "/DWebView2Installer=$webviewVendor" `
    "/D$webviewDefine" `
    "/O$outputRoot" `
    $issPath
if ($LASTEXITCODE -ne 0) {
    throw "ISCC failed with exit code $LASTEXITCODE."
}

Write-Host "==> Done. Output under $outputRoot"
