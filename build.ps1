# BF1 Pro Bot 独立构建脚本（MSYS2 ucrt64 gcc）
# 用法:
#   powershell -ExecutionPolicy Bypass -File .\build.ps1
#   powershell -ExecutionPolicy Bypass -File .\build.ps1 -Test
param(
    [string]$Gcc = "C:\msys64\ucrt64\bin\gcc.exe",
    [string]$Out = "build\dinput8.dll",
    [switch]$Test
)
$ErrorActionPreference = "Stop"
if (-not (Test-Path -LiteralPath $Gcc)) {
    $cand = (Get-Command gcc -ErrorAction SilentlyContinue)
    if ($cand) { $Gcc = $cand.Source } else { throw "gcc not found: $Gcc" }
}
$Gcc = (Resolve-Path -LiteralPath $Gcc).Path
$toolDir = Split-Path -Parent $Gcc
$objdump = Join-Path $toolDir "objdump.exe"
$ar = Join-Path $toolDir "ar.exe"
foreach ($t in @($objdump, $ar)) {
    if (-not (Test-Path -LiteralPath $t)) { throw "Tool not found: $t" }
}

Push-Location -LiteralPath $PSScriptRoot
$origPath = $env:PATH
try {
    $env:PATH = "$toolDir;$origPath"
    $outDir = Split-Path -Parent $Out
    if ($outDir -and -not (Test-Path -LiteralPath $outDir)) {
        New-Item -ItemType Directory -Path $outDir | Out-Null
    }

    $Gxx = Join-Path $toolDir "g++.exe"
    $cflags = @('-O2', '-Wall', '-Wextra', '-Werror', '-Wno-cast-function-type', '-Iinclude')
    $cxxflags = @('-O2', '-std=c++17', '-fno-exceptions', '-fno-rtti', '-fno-threadsafe-statics', '-Iinclude', '-Ithird_party\recastnavigation\Detour\Include')

    # 1. Compile all core & foundation C modules + Detour C++ runtime into libbf1probot.a
    $modules = @('bf1_hal', 'bf1_hook_engine', 'bf1_config', 'bf1_perf_lod', 'bf1_nav_dump', 'bf1_portals', 'bf1_zone_map', 'bf1_hpa_nav', 'bf1_flow_nav', 'bf1_nav_router', 'bf1_suppress')
    $objs = @()
    foreach ($m in $modules) {
        $obj = "$outDir\$m.o"
        & $Gcc @cflags -c "src\$m.c" -o $obj
        if ($LASTEXITCODE -ne 0) { throw "compile src\$m.c failed" }
        $objs += $obj
    }
    $detourSrcs = @(Get-ChildItem "third_party\recastnavigation\Detour\Source\*.cpp" | ForEach-Object { $_.FullName })
    $detourSrcs += (Resolve-Path "src\bf1_detour_nav.cpp").Path
    foreach ($ds in $detourSrcs) {
        $base = [System.IO.Path]::GetFileNameWithoutExtension($ds)
        $obj = "$outDir\$base.o"
        & $Gxx @cxxflags -c $ds -o $obj
        if ($LASTEXITCODE -ne 0) { throw "compile $ds failed" }
        $objs += $obj
    }
    $libPath = "$outDir\libbf1probot.a"
    & $ar rcs $libPath @objs
    if ($LASTEXITCODE -ne 0) { throw "ar $libPath failed" }

    # 2. Build standalone dinput8.dll proxy
    & $Gcc @cflags -shared -static -static-libgcc '-mcrtdll=ucrtbase' `
        -o $Out src\dinput8_proxy.c $libPath dinput8.def
    if ($LASTEXITCODE -ne 0) { throw "link dinput8.dll failed" }

    # 2b. Build standalone offline precompute CLI tool
    $cliExe = "$outDir\bf1_offline_precompute.exe"
    & $Gcc @cflags -municode -static -static-libgcc -o $cliExe tools\bf1_offline_precompute.c $libPath
    if ($LASTEXITCODE -ne 0) { throw "compile $cliExe failed" }

    # 3. Verify imports & exports
    $pe = & $objdump -p $Out
    if ($LASTEXITCODE -ne 0) { throw "objdump exited with $LASTEXITCODE" }

    $deps = @($pe | Select-String 'DLL Name:\s*(\S+)$' | ForEach-Object { $_.Matches[0].Groups[1].Value })
    $expectedDeps = 'KERNEL32.dll', 'ucrtbase.dll'
    if ($deps.Count -ne 2 -or (Compare-Object @($deps | Sort-Object) @($expectedDeps | Sort-Object))) {
        throw "Unexpected imports: $($deps -join ', ')"
    }

    $expectedExports = @(
        @{ Ord = 1; Name = 'DirectInput8Create' },
        @{ Ord = 2; Name = 'DllCanUnloadNow' },
        @{ Ord = 3; Name = 'DllGetClassObject' },
        @{ Ord = 4; Name = 'DllRegisterServer' },
        @{ Ord = 5; Name = 'DllUnregisterServer' },
        @{ Ord = 6; Name = 'GetdfDIJoystick' }
    )
    $peText = $pe -join "`n"
    foreach ($exp in $expectedExports) {
        $pat = "(?m)\+base\[\s*$($exp.Ord)\]\s+\d+\s+$([regex]::Escape($exp.Name))\r?$"
        if ($peText -notmatch $pat) {
            throw "Export mismatch or missing: @$($exp.Ord) $($exp.Name)"
        }
    }

    $outPath = (Resolve-Path -LiteralPath $Out).Path
    $outSize = (Get-Item -LiteralPath $outPath).Length
    Write-Host "built $outPath ($outSize bytes) + $libPath"
    foreach ($dll in $deps) { Write-Host "DLL Name: $dll" }

    # 4. Optional unit test build & run
    if ($Test) {
        $testExe = "$outDir\test_hal.exe"
        & $Gcc @cflags -static -static-libgcc -o $testExe tests\test_hal_abstraction.c $libPath
        if ($LASTEXITCODE -ne 0) { throw "compile test_hal.exe failed" }
        & $testExe
        if ($LASTEXITCODE -ne 0) { throw "test_hal.exe failed with $LASTEXITCODE" }
    }
} finally {
    Pop-Location
    $env:PATH = $origPath
}
