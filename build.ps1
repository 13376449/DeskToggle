#Requires -Version 5.1
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $root

$outExe = Join-Path $root 'DeskToggle.exe'
$resObj = Join-Path $root 'DeskToggle.res.o'
$resFile = Join-Path $root 'DeskToggle.res'

function Find-Tool([string]$name, [string[]]$extraDirs) {
    $cmd = Get-Command $name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    foreach ($d in $extraDirs) {
        $p = Join-Path $d $name
        if (Test-Path $p) { return $p }
    }
    return $null
}

$wingetLinks = Join-Path $env:LOCALAPPDATA 'Microsoft\WinGet\Links'
$wingetPkgs  = Join-Path $env:LOCALAPPDATA 'Microsoft\WinGet\Packages'
$w64Devkit   = Join-Path $env:LOCALAPPDATA 'Programs\w64devkit\bin'
$extraDirs = @($w64Devkit, $wingetLinks, 'C:\mingw64\bin', 'C:\msys64\ucrt64\bin', 'C:\msys64\mingw64\bin', 'C:\Program Files\LLVM\bin')
if (Test-Path $wingetPkgs) {
    Get-ChildItem $wingetPkgs -Directory -ErrorAction SilentlyContinue | ForEach-Object {
        Get-ChildItem $_.FullName -Filter 'bin' -Directory -Recurse -Depth 3 -ErrorAction SilentlyContinue | ForEach-Object {
            $extraDirs += $_.FullName
        }
    }
}

$gxx = Find-Tool 'g++.exe' $extraDirs
$clangxx = Find-Tool 'clang++.exe' $extraDirs

if ($gxx) {
    $binDir = Split-Path -Parent $gxx
    $windres = Find-Tool 'windres.exe' @($binDir)
    Write-Host "[Build] 使用 GCC/MinGW: $gxx"
    if ($windres) {
        & $windres -c 65001 -i 'DeskToggle.rc' -O coff -o $resObj
        if ($LASTEXITCODE -ne 0) { throw "windres 编译资源失败" }
    }
    $args = @(
        '-std=c++17', '-O2', '-s', '-Wall', '-Wextra',
        '-municode', '-mwindows',
        '-static', '-static-libgcc', '-static-libstdc++',
        'DeskToggle.cpp'
    )
    if (Test-Path $resObj) { $args += $resObj }
    $args += @('-o', $outExe, '-luser32', '-lshell32', '-ladvapi32', '-lpsapi', '-lcomctl32')
    & $gxx @args
    if ($LASTEXITCODE -ne 0) { throw "g++ 编译失败" }
    Remove-Item $resObj -ErrorAction SilentlyContinue
} elseif ($clangxx) {
    $binDir = Split-Path -Parent $clangxx
    $windres = Find-Tool 'llvm-windres.exe' @($binDir)
    if (-not $windres) { $windres = Find-Tool 'windres.exe' @($binDir) }
    Write-Host "[Build] 使用 LLVM-MinGW Clang: $clangxx"
    if ($windres) {
        & $windres -c 65001 -i 'DeskToggle.rc' -O coff -o $resObj
        if ($LASTEXITCODE -ne 0) { throw "windres 编译资源失败" }
    }
    $args = @(
        '-std=c++17', '-O2', '-s', '-Wall', '-Wextra',
        '-municode', '-mwindows',
        '-static',
        'DeskToggle.cpp'
    )
    if (Test-Path $resObj) { $args += $resObj }
    $args += @('-o', $outExe, '-luser32', '-lshell32', '-ladvapi32', '-lpsapi', '-lcomctl32')
    & $clangxx @args
    if ($LASTEXITCODE -ne 0) { throw "clang++ 编译失败" }
    Remove-Item $resObj -ErrorAction SilentlyContinue
} else {
    throw "未找到可用的 C++ 编译器 (g++/clang++)，请先安装 MinGW-w64 或 LLVM-MinGW。"
}

$info = Get-Item $outExe
Write-Host "[Success] 已生成独立可执行文件: $($info.FullName) ($([Math]::Round($info.Length / 1KB, 1)) KB)"
