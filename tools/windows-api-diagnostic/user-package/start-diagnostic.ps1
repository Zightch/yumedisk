$ErrorActionPreference = 'Stop'

$scriptPath = $MyInvocation.MyCommand.Path
$packageDir = [System.IO.Path]::GetDirectoryName($scriptPath)
$runDir = $null
$runtimeInfo = $null
$exitCode = 1

try {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    $administrator = [Security.Principal.WindowsBuiltInRole]::Administrator

    if (-not $principal.IsInRole($administrator)) {
        $powershellPath = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
        $elevationArguments = '-NoLogo -NoProfile -ExecutionPolicy Bypass -File "{0}"' -f $scriptPath
        try {
            Start-Process -FilePath $powershellPath -Verb RunAs -ArgumentList $elevationArguments | Out-Null
            exit 0
        }
        catch {
            Write-Host 'Administrator permission was not granted.' -ForegroundColor Red
            Write-Host $_.Exception.Message -ForegroundColor Red
            Read-Host 'Press Enter to close'
            exit 1
        }
    }

    $targetPath = Join-Path $packageDir 'tauri-client.exe'
    $launcherPath = Join-Path $packageDir 'yumedisk-diagnostic-launcher.exe'
    $diagnosticDllPath = Join-Path $packageDir 'yumedisk-winapi-diagnostic.dll'
    $requiredPaths = @($targetPath, $launcherPath, $diagnosticDllPath)

    foreach ($requiredPath in $requiredPaths) {
        if (-not (Test-Path -LiteralPath $requiredPath -PathType Leaf)) {
            throw "Required file is missing: $requiredPath"
        }
    }

    $running = @(Get-Process -Name 'tauri-client' -ErrorAction SilentlyContinue)
    if ($running.Count -gt 0) {
        Write-Host 'Please close all existing tauri-client processes, then run this script again.' -ForegroundColor Yellow
        Read-Host 'Press Enter to close'
        exit 1
    }

    $desktopPath = [Environment]::GetFolderPath([Environment+SpecialFolder]::DesktopDirectory)
    $logRoot = Join-Path $desktopPath 'yumedisk-diagnostic-log'
    New-Item -ItemType Directory -Path $logRoot -Force | Out-Null

    $runName = Get-Date -Format 'yyyyMMdd-HHmmss'
    $runDir = Join-Path $logRoot $runName
    $suffix = 1
    while (Test-Path -LiteralPath $runDir) {
        $runDir = Join-Path $logRoot ('{0}-{1}' -f $runName, $suffix)
        $suffix++
    }
    New-Item -ItemType Directory -Path $runDir -Force | Out-Null
    $runtimeInfo = Join-Path $runDir 'runtime-info.txt'

    $os = Get-CimInstance Win32_OperatingSystem
    $lines = @(
        'YumeDisk Windows user diagnostic run',
        ('started_local={0}' -f (Get-Date -Format 'o')),
        ('computer={0}' -f $env:COMPUTERNAME),
        ('user={0}' -f $env:USERNAME),
        ('os={0}' -f $os.Caption),
        ('os_version={0}' -f $os.Version),
        ('package_dir={0}' -f $packageDir),
        ('log_dir={0}' -f $runDir),
        ''
    )

    $artifactPaths = @(
        $targetPath,
        $launcherPath,
        $diagnosticDllPath,
        (Join-Path $packageDir 'tauri_client.pdb'),
        (Join-Path $packageDir 'tauri_client_lib.pdb')
    )
    foreach ($artifactPath in $artifactPaths) {
        if (Test-Path -LiteralPath $artifactPath -PathType Leaf) {
            $item = Get-Item -LiteralPath $artifactPath
            $hash = Get-FileHash -LiteralPath $artifactPath -Algorithm SHA256
            $lines += ('artifact={0}' -f $item.Name)
            $lines += ('artifact_size={0}' -f $item.Length)
            $lines += ('artifact_last_write={0}' -f $item.LastWriteTimeUtc.ToString('o'))
            $lines += ('artifact_sha256={0}' -f $hash.Hash)
            $lines += ''
        }
    }
    $utf8Bom = New-Object System.Text.UTF8Encoding -ArgumentList $true
    [System.IO.File]::WriteAllLines($runtimeInfo, $lines, $utf8Bom)

    Write-Host 'Diagnostic hook will be injected before tauri-client starts.' -ForegroundColor Cyan
    Write-Host ('Logs: {0}' -f $runDir) -ForegroundColor Cyan
    Write-Host 'Use the disk normally. Keep this window open until the test is finished.' -ForegroundColor Yellow

    $quote = [char]34
    $processStartInfo = New-Object System.Diagnostics.ProcessStartInfo
    $processStartInfo.FileName = $launcherPath
    $processStartInfo.WorkingDirectory = $packageDir
    $processStartInfo.UseShellExecute = $false
    $processStartInfo.Arguments = $quote.ToString() + $targetPath + $quote + ' ' +
        $quote.ToString() + $runDir + $quote + ' ' +
        $quote.ToString() + $quote + ' ' +
        $quote.ToString() + $runDir + $quote

    $process = [System.Diagnostics.Process]::Start($processStartInfo)
    if ($null -eq $process) {
        throw 'Could not start the diagnostic launcher.'
    }
    $process.WaitForExit()
    $exitCode = $process.ExitCode
    Add-Content -LiteralPath $runtimeInfo -Value ('launcher_exit_code={0}' -f $exitCode) -Encoding UTF8
}
catch {
    Write-Host 'Diagnostic startup failed.' -ForegroundColor Red
    Write-Host $_.Exception.Message -ForegroundColor Red
    if ($null -ne $runDir) {
        Add-Content -LiteralPath (Join-Path $runDir 'launcher-error.txt') -Value $_.ToString() -Encoding UTF8
    }
    Read-Host 'Press Enter to close'
    exit 1
}

Write-Host ('Diagnostic process exited with code {0}.' -f $exitCode) -ForegroundColor Cyan
if ($exitCode -eq 0) {
    Write-Host 'The log folder will open now. Send the complete run folder to the developer.' -ForegroundColor Green
}
else {
    Write-Host 'The target exited abnormally. Send the complete run folder and this console message.' -ForegroundColor Yellow
}

$explorerArgument = ([char]34).ToString() + $runDir + ([char]34).ToString()
Start-Process -FilePath 'explorer.exe' -ArgumentList $explorerArgument | Out-Null
Read-Host 'Press Enter to close'
exit $exitCode
