param(
    [string]$Compiler = "$env:LOCALAPPDATA/ReCapture/toolchain/llvm-mingw-20261117-ucrt-x86_64/bin/clang++.exe"
)

$ErrorActionPreference = 'Stop'
$buildDirectory = Join-Path $PSScriptRoot 'build'
$source = Join-Path $PSScriptRoot 'main.cpp'
$output = Join-Path $buildDirectory 'ReCapture.exe'

New-Item -ItemType Directory -Force -Path $buildDirectory | Out-Null
& $Compiler --target=x86_64-w64-windows-gnu -std=c++17 -O2 -Wall -Wextra -Wformat `
    -DUNICODE -D_UNICODE -DNOMINMAX -DWIN32_LEAN_AND_MEAN -municode -mwindows -static `
    $source -o $output -lole32 -loleaut32 -lstrmiids -luser32 -lgdi32 -lshell32
if ($LASTEXITCODE -ne 0) {
    throw "El compilador terminó con código $LASTEXITCODE."
}

Write-Output $output
