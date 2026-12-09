<#
.SYNOPSIS
  Apply the BF1BOT HPA* Navigation & Multi-Bot LOD addon onto an upstream
  bf1_bot-Optimize-0.5.21 checkout and build dinput8.dll using its native build.ps1.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File .\apply_and_build.ps1 -HookDir "..\bf1_bot-Optimize-0.5.21"
  powershell -ExecutionPolicy Bypass -File .\apply_and_build.ps1 -HookDir "..\bf1_bot-Optimize-0.5.21" -GameDir "G:\bf\Battlefield 1"
  powershell -ExecutionPolicy Bypass -File .\apply_and_build.ps1 -HookDir "..\bf1_bot-Optimize-0.5.21" -Restore
#>
param(
    [string]$HookDir = "",
    [string]$GameDir = "",
    [string]$Gcc = "C:\msys64\ucrt64\bin\gcc.exe",
    [switch]$NoBuild,
    [switch]$Restore
)

$ErrorActionPreference = "Stop"

if (-not $HookDir) {
    $cand = Join-Path (Split-Path -Parent $PSScriptRoot) "bf1_bot-Optimize-0.5.21"
    if (Test-Path -LiteralPath (Join-Path $cand "proxy\build.ps1")) {
        $HookDir = $cand
    } else {
        $HookDir = Read-Host "请输入原版 Hook 项目目录路径 (包含 proxy\build.ps1)"
    }
}

$HookDir = (Resolve-Path -LiteralPath $HookDir).Path
$buildScript = Join-Path $HookDir "proxy\build.ps1"
if (-not (Test-Path -LiteralPath $buildScript)) {
    throw "未在目标目录找到 proxy\build.ps1，请确认路径是否为 bf1_bot-Optimize-0.5.21 根目录: $HookDir"
}

$overlayDir = Join-Path $PSScriptRoot "overlay"
$backupDir  = Join-Path $HookDir ".hpa_addon_backup"
$overlayFiles = Get-ChildItem -Path $overlayDir -Recurse -File

if ($Restore) {
    if (-not (Test-Path -LiteralPath $backupDir)) {
        throw "未找到备份目录 $backupDir，无法还原。"
    }
    Write-Host "[1/2] 正在还原原版 Hook 项目文件..." -ForegroundColor Cyan
    foreach ($f in $overlayFiles) {
        $rel = $f.FullName.Substring($overlayDir.Length + 1)
        $dst = Join-Path $HookDir $rel
        $bak = Join-Path $backupDir $rel
        if (Test-Path -LiteralPath $bak) {
            Copy-Item -Force -LiteralPath $bak -Destination $dst
        } elseif (Test-Path -LiteralPath $dst) {
            Remove-Item -Force -LiteralPath $dst
        }
    }
    Remove-Item -Recurse -Force -LiteralPath $backupDir
    Write-Host "[2/2] 已完整还原至原版 Hook 项目状态。" -ForegroundColor Green
    exit 0
}

Write-Host "[1/3] 备份原版文件并覆盖插件文件 -> $HookDir" -ForegroundColor Cyan
$needBackup = -not (Test-Path -LiteralPath $backupDir)
foreach ($f in $overlayFiles) {
    $rel = $f.FullName.Substring($overlayDir.Length + 1)
    $dst = Join-Path $HookDir $rel
    $dstParent = Split-Path -Parent $dst
    if (-not (Test-Path -LiteralPath $dstParent)) {
        New-Item -ItemType Directory -Force -Path $dstParent | Out-Null
    }
    if ($needBackup -and (Test-Path -LiteralPath $dst)) {
        $bak = Join-Path $backupDir $rel
        $bakParent = Split-Path -Parent $bak
        if (-not (Test-Path -LiteralPath $bakParent)) {
            New-Item -ItemType Directory -Force -Path $bakParent | Out-Null
        }
        Copy-Item -Force -LiteralPath $dst -Destination $bak
    }
    Copy-Item -Force -LiteralPath $f.FullName -Destination $dst
}
Write-Host "      已覆盖 $($overlayFiles.Count) 个文件。" -ForegroundColor Gray

if ($NoBuild) {
    Write-Host "[完成] 已完成覆盖（-NoBuild 模式）。你可以手动运行: $buildScript" -ForegroundColor Green
    exit 0
}

Write-Host "[2/3] 调用原项目 proxy\build.ps1 编译 dinput8.dll ..." -ForegroundColor Cyan
$outDll = Join-Path $HookDir "proxy\dinput8.dll"
& powershell -ExecutionPolicy Bypass -File $buildScript -Gcc $Gcc -Out $outDll
if ($LASTEXITCODE -ne 0) {
    throw "proxy\build.ps1 编译失败 (exit=$LASTEXITCODE)"
}

if ($GameDir) {
    $GameDir = (Resolve-Path -LiteralPath $GameDir).Path
    Write-Host "[3/3] 自动部署到游戏目录 -> $GameDir" -ForegroundColor Cyan
    Copy-Item -Force -LiteralPath $outDll -Destination (Join-Path $GameDir "dinput8.dll")
    $iniDst = Join-Path $GameDir "bf1bot_tweaks.ini"
    if (-not (Test-Path -LiteralPath $iniDst)) {
        Copy-Item -Force -LiteralPath (Join-Path $HookDir "patches\bf1bot_tweaks.ini") -Destination $iniDst
    } else {
        Write-Host "      检测到游戏目录已有 bf1bot_tweaks.ini，已保留你的自定义配置（新开关均使用默认值生效）。" -ForegroundColor Yellow
    }
    Write-Host "[完成] 部署成功！直接启动离线游戏即可体验。" -ForegroundColor Green
} else {
    Write-Host "[3/3] 编译成功！" -ForegroundColor Green
    Write-Host "      产物位置: $outDll" -ForegroundColor White
    Write-Host "      请将 dinput8.dll（及可选的 patches\bf1bot_tweaks.ini）复制到战地 1 游戏根目录即可开始游戏。" -ForegroundColor Yellow
}
