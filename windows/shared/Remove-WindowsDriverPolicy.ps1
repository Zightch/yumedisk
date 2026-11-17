#Requires -Version 5.1
<#
.SYNOPSIS
    移除 Windows Driver Policy（2026-04 更新引入的内核驱动 WHCP 强制策略）

.DESCRIPTION
    背景：2026 年 4 月更新引入 "Microsoft Windows Driver Policy"。它先处于评估/审计模式
    （只记 3076 事件、不拦截），系统满足 250 小时运行时间 + 3 次重启且零违规后自动转为
    强制模式（记 3077 事件并拦截）。此后所有未经 WHCP/WHQL 签名（含早已废弃的
    cross-signing 交叉签名）的内核驱动都被视为“未签名”，加载失败：
        设备管理器 Code 39 / 内核状态 0xC000026C / 事件 3077 + 3004

    本脚本按微软官方文档移除该策略：
        1. 备份并删除 %windir%\System32\CodeIntegrity\CIPolicies 下相关 .cip
        2. 备份并删除 EFI 系统分区 \EFI\Microsoft\Boot\CiPolicies 下同名 .cip
        3. 需要重启生效

    策略 ID 是微软固定值，所有受影响主机一致：
        784C4414-79F4-4C32-A6A5-F0FB42A51D0D   Cross Certificates ... Audit（审计版）
        8F9CB695-5D48-48D6-A329-7202B44607E3   Cross Certificates ... Enforce（强制版）
        D2BDA982-CCF6-4344-AC5B-0B44427B6816   Windows Driver Policy（派生，若单独存在）

.PARAMETER Apply
    真正执行删除。不加此参数时只做“演练”：扫描并列出将要删除的文件，不改动任何东西。

.PARAMETER Verify
    只做状态检查：策略文件是否还在、YumeDisk 设备状态、最近的 3076/3077 事件。

.PARAMETER Force
    安全启动仍开启时也继续执行。官方要求先关闭安全启动，否则重启后策略可能被重新套用。

.PARAMETER BackupRoot
    备份目录。默认是脚本所在目录下的 WindowsDriverPolicyBackup\<时间戳>\

.EXAMPLE
    .\Remove-WindowsDriverPolicy.ps1
    演练：只列出会被删除的文件

.EXAMPLE
    .\Remove-WindowsDriverPolicy.ps1 -Apply
    备份并删除，随后重启

.EXAMPLE
    .\Remove-WindowsDriverPolicy.ps1 -Verify
    检查当前状态
#>
[CmdletBinding()]
param(
    [switch]$Apply,
    [switch]$Verify,
    [switch]$Force,
    [string]$BackupRoot
)

$ErrorActionPreference = 'Stop'

# 备份目录默认放在脚本所在目录，便于随脚本一起拷走
if ([string]::IsNullOrWhiteSpace($BackupRoot)) {
    $scriptDir = if ($PSScriptRoot) { $PSScriptRoot } else { (Get-Location).Path }
    $BackupRoot = Join-Path $scriptDir 'WindowsDriverPolicyBackup'
}

$PolicyGuids = @(
    '784C4414-79F4-4C32-A6A5-F0FB42A51D0D',
    '8F9CB695-5D48-48D6-A329-7202B44607E3',
    'D2BDA982-CCF6-4344-AC5B-0B44427B6816'
)

$WindowsPolicyRoot = Join-Path $env:windir 'System32\CodeIntegrity\CIPolicies'

function Write-Head {
    param([string]$Text)
    Write-Host ''
    Write-Host ('=' * 68) -ForegroundColor DarkGray
    Write-Host $Text -ForegroundColor Cyan
    Write-Host ('=' * 68) -ForegroundColor DarkGray
}

function Test-IsAdmin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return (New-Object Security.Principal.WindowsPrincipal($id)).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-PolicyFiles {
    param([string]$Root)
    if (-not (Test-Path -LiteralPath $Root)) { return @() }
    $all = Get-ChildItem -LiteralPath $Root -Recurse -File -Force -ErrorAction SilentlyContinue |
        Where-Object { $_.Extension -eq '.cip' }
    $hit = foreach ($f in $all) {
        foreach ($g in $PolicyGuids) {
            if ($f.Name -like "*$g*") { $f; break }
        }
    }
    return @($hit)
}

function Mount-EfiPartition {
    foreach ($letter in @('S', 'T', 'U', 'V', 'W', 'R', 'Q', 'P', 'O', 'N')) {
        $root = "${letter}:"
        if (Test-Path -LiteralPath "$root\") { continue }
        $null = & mountvol.exe "$root" /s 2>&1
        if (Test-Path -LiteralPath "$root\EFI") { return $root }
        $null = & mountvol.exe "$root" /d 2>&1
    }
    return $null
}

function Get-RecentCiEvents {
    param([int]$Days = 7)
    $since = (Get-Date).AddDays(-$Days)
    Get-WinEvent -LogName 'Microsoft-Windows-CodeIntegrity/Operational' -MaxEvents 2000 -ErrorAction SilentlyContinue |
        Where-Object { $_.TimeCreated -gt $since -and ($_.Id -eq 3076 -or $_.Id -eq 3077) }
}

# ---------------------------------------------------------------- 状态检查
function Invoke-Verify {
    Write-Head '当前状态检查'

    Write-Host '[1] 策略文件'
    $win = Get-PolicyFiles -Root $WindowsPolicyRoot
    if ($win.Count -eq 0) {
        Write-Host '    Windows 目录下未发现目标策略文件' -ForegroundColor Green
    } else {
        $win | ForEach-Object { Write-Host ('    ' + $_.FullName) -ForegroundColor Yellow }
    }

    if (Test-IsAdmin) {
        $efi = Mount-EfiPartition
        if ($efi) {
            $efiFiles = Get-PolicyFiles -Root (Join-Path "$efi\" 'EFI\Microsoft\Boot\CiPolicies')
            if ($efiFiles.Count -eq 0) {
                Write-Host '    EFI 分区下未发现目标策略文件' -ForegroundColor Green
            } else {
                $efiFiles | ForEach-Object { Write-Host ('    ' + $_.FullName) -ForegroundColor Yellow }
            }
            $null = & mountvol.exe "$efi" /d 2>&1
        } else {
            Write-Host '    无法挂载 EFI 系统分区（可能已加密或被占用）' -ForegroundColor DarkYellow
        }
    } else {
        Write-Host '    非管理员权限，跳过 EFI 分区扫描' -ForegroundColor DarkYellow
    }

    Write-Host ''
    Write-Host '[2] YumeDisk 设备状态'
    $devs = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -match 'YumeDisk' }
    if ($devs) {
        $devs | ForEach-Object {
            $color = if ($_.Status -eq 'OK') { 'Green' } else { 'Red' }
            Write-Host ('    ' + $_.FriendlyName + ' | ' + $_.Status + ' | Problem=' + $_.Problem) -ForegroundColor $color
        }
    } else {
        Write-Host '    未找到 YumeDisk 设备' -ForegroundColor DarkYellow
    }

    Write-Host ''
    Write-Host '[3] 最近 7 天的代码完整性事件（3076 审计 / 3077 拦截）'
    $ev = @(Get-RecentCiEvents -Days 7)
    if ($ev.Count -eq 0) {
        Write-Host '    无 3076/3077 事件' -ForegroundColor Green
    } else {
        $blocked = @($ev | Where-Object { $_.Id -eq 3077 })
        $audited = @($ev | Where-Object { $_.Id -eq 3076 })
        Write-Host ('    3077 拦截: ' + $blocked.Count + ' 条    3076 审计: ' + $audited.Count + ' 条')
        $ev | Group-Object Id | ForEach-Object {
            $last = ($_.Group | Sort-Object TimeCreated | Select-Object -Last 1)
            $tag = if ($_.Name -eq '3077') { '拦截(强制模式)' } else { '审计(评估模式)' }
            Write-Host ('    ID=' + $_.Name + ' ' + $tag + ' 共 ' + $_.Count + ' 次，最后一次 ' + $last.TimeCreated) -ForegroundColor DarkGray
        }
    }
}

# ---------------------------------------------------------------- 主流程
Write-Head 'Windows Driver Policy 清理工具'

if ($Verify) {
    Invoke-Verify
    return
}

if (-not (Test-IsAdmin)) {
    Write-Host '需要管理员权限运行。' -ForegroundColor Red
    Write-Host '请右键“以管理员身份运行”，或直接双击同目录下的一键脚本。' -ForegroundColor Red
    exit 1
}

# 安全启动检查
$secureBoot = $null
try { $secureBoot = Confirm-SecureBootUEFI } catch { $secureBoot = $null }
if ($secureBoot -eq $true) {
    Write-Host '检测到安全启动（Secure Boot）处于开启状态。' -ForegroundColor Yellow
    Write-Host '微软官方步骤要求先关闭安全启动，否则重启后策略可能被重新套用。' -ForegroundColor Yellow
    if (-not $Force) {
        Write-Host '已中止。进 UEFI 关闭安全启动后重试，或加 -Force 强制继续。' -ForegroundColor Red
        exit 2
    }
    Write-Host '已指定 -Force，继续执行。' -ForegroundColor DarkYellow
}

Write-Host ''
Write-Host ('备份目录: ' + $BackupRoot) -ForegroundColor DarkGray
Write-Host '[1] 扫描策略文件'

$targets = @()
$winFiles = Get-PolicyFiles -Root $WindowsPolicyRoot
foreach ($f in $winFiles) {
    $targets += [pscustomobject]@{ Path = $f.FullName; Where = 'Windows'; Name = $f.Name }
}
Write-Host ('    Windows 目录: ' + $winFiles.Count + ' 个')

$efiRoot = $null
$efi = Mount-EfiPartition
if ($efi) {
    $efiRoot = $efi
    $efiFiles = Get-PolicyFiles -Root (Join-Path "$efi\" 'EFI\Microsoft\Boot\CiPolicies')
    foreach ($f in $efiFiles) {
        $targets += [pscustomobject]@{ Path = $f.FullName; Where = 'EFI'; Name = $f.Name }
    }
    Write-Host ('    EFI 分区  : ' + $efiFiles.Count + ' 个（挂载于 ' + $efi + '）')
} else {
    Write-Host '    EFI 分区  : 挂载失败，跳过' -ForegroundColor DarkYellow
}

if ($targets.Count -eq 0) {
    Write-Host ''
    Write-Host '没有找到目标策略文件，可能已经清理过，或系统尚未推送该策略。' -ForegroundColor Green
    if ($efiRoot) { $null = & mountvol.exe "$efiRoot" /d 2>&1 }
    exit 0
}

Write-Host ''
Write-Host '[2] 即将处理的文件'
$targets | ForEach-Object { Write-Host ('    [' + $_.Where + '] ' + $_.Path) -ForegroundColor Yellow }

if (-not $Apply) {
    if ($efiRoot) { $null = & mountvol.exe "$efiRoot" /d 2>&1 }
    Write-Host ''
    Write-Host '以上为演练结果，未改动任何文件。' -ForegroundColor Cyan
    Write-Host '确认无误后加 -Apply 执行（或双击一键脚本并选择删除）。' -ForegroundColor Cyan
    exit 0
}

Write-Host ''
Write-Host '[3] 备份'
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$backupDir = Join-Path $BackupRoot $stamp
New-Item -ItemType Directory -Path $backupDir -Force | Out-Null
$manifest = @()
foreach ($t in $targets) {
    $dest = Join-Path $backupDir ($t.Where + '_' + $t.Name)
    try {
        Copy-Item -LiteralPath $t.Path -Destination $dest -Force -ErrorAction Stop
        $manifest += ($t.Path + ' => ' + $dest)
        Write-Host ('    已备份 ' + $t.Name + ' (' + $t.Where + ')') -ForegroundColor Green
    } catch {
        Write-Host ('    备份失败: ' + $t.Path + ' -> ' + $_.Exception.Message) -ForegroundColor Red
    }
}
$manifest | Out-File -FilePath (Join-Path $backupDir 'manifest.txt') -Encoding utf8
Write-Host ('    备份目录: ' + $backupDir) -ForegroundColor DarkGray

Write-Host ''
Write-Host '[4] 删除'
$ok = 0
$fail = 0
foreach ($t in $targets) {
    $done = $false
    try {
        Remove-Item -LiteralPath $t.Path -Force -ErrorAction Stop
        $done = $true
    } catch {
        # Windows 目录下的策略文件由 TrustedInstaller 持有且阻断继承，
        # Administrators 只有读取权限，直接删除会被拒绝，需要先接管所有权再重试。
        Write-Host ('    直接删除被拒绝，尝试接管所有权: ' + $t.Name) -ForegroundColor DarkYellow
        try {
            $null = & takeown.exe /f $t.Path /a 2>&1
            $null = & icacls.exe $t.Path /grant '*S-1-5-32-544:(F)' 2>&1
            Remove-Item -LiteralPath $t.Path -Force -ErrorAction Stop
            $done = $true
        } catch {
            Write-Host ('        ' + $_.Exception.Message) -ForegroundColor DarkRed
        }
    }

    if ($done) {
        Write-Host ('    已删除 [' + $t.Where + '] ' + $t.Name) -ForegroundColor Green
        $ok++
    } else {
        Write-Host ('    删除失败 [' + $t.Where + '] ' + $t.Path) -ForegroundColor Red
        $fail++
    }
}

if ($efiRoot) { $null = & mountvol.exe "$efiRoot" /d 2>&1 }

Write-Head '完成'
Write-Host ('删除成功 ' + $ok + ' 个，失败 ' + $fail + ' 个') -ForegroundColor Cyan
if ($ok -gt 0) {
    Write-Host ''
    Write-Host '接下来：' -ForegroundColor White
    Write-Host '  1. 重启计算机（策略在启动时加载，必须重启才生效）'
    Write-Host '  2. 重启后运行本脚本的 -Verify 检查设备状态，或看设备管理器'
    Write-Host '  3. 若原本关闭了安全启动，可按需重新开启'
    Write-Host ''
    Write-Host '注意：后续 Windows 功能更新有可能重新下发该策略，届时需再跑一次。' -ForegroundColor DarkYellow
    Write-Host ('回滚：把 ' + $backupDir + ' 里的 .cip 复制回原路径（EFI 需重新挂载）并重启。') -ForegroundColor DarkGray
}
