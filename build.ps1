param(
    [string]$Compiler = "$env:LOCALAPPDATA/ReCapture/toolchain/llvm-mingw-20261117-ucrt-x86_64/bin/clang++.exe",
    [string]$ResourceCompiler = ''
)

$ErrorActionPreference = 'Stop'
$buildDirectory = Join-Path $PSScriptRoot 'build'
$source = Join-Path $PSScriptRoot 'main.cpp'
$sinkSource = Join-Path $PSScriptRoot 'dshow_sink.cpp'
$rendererSource = Join-Path $PSScriptRoot 'd3d11_renderer.cpp'
$resourceSource = Join-Path $PSScriptRoot 'ReCapture.rc'
$resourceObject = Join-Path $buildDirectory 'ReCapture.res.o'
$output = Join-Path $buildDirectory 'ReCapture.exe'

$compilerDirectory = Split-Path -Parent $Compiler
if (-not $ResourceCompiler) {
    $candidates = @(
        'x86_64-w64-mingw32-windres.exe',
        'llvm-windres.exe',
        'windres.exe',
        'x86_64-w64-mingw32-windres',
        'llvm-windres',
        'windres'
    )
    if ($compilerDirectory) {
        foreach ($candidate in $candidates) {
            $candidatePath = Join-Path $compilerDirectory $candidate
            if (Test-Path -LiteralPath $candidatePath) {
                $ResourceCompiler = $candidatePath
                break
            }
        }
    }
    if (-not $ResourceCompiler) {
        foreach ($candidate in $candidates) {
            $command = Get-Command -Name $candidate -ErrorAction SilentlyContinue
            if ($command) {
                $ResourceCompiler = $command.Source
                break
            }
        }
    }
    if (-not $ResourceCompiler) {
        throw 'No se encontró windres ni llvm-windres junto al compilador o en PATH.'
    }
}

New-Item -ItemType Directory -Force -Path $buildDirectory | Out-Null

$previousPath = $env:PATH
try {
    if ($compilerDirectory) {
        $env:PATH = "$compilerDirectory$([IO.Path]::PathSeparator)$previousPath"
    }
    & $ResourceCompiler --target=pe-x86-64 -O coff -I $PSScriptRoot -i $resourceSource -o $resourceObject
    if ($LASTEXITCODE -ne 0) {
        throw "El compilador de recursos terminó con código $LASTEXITCODE."
    }
} finally {
    $env:PATH = $previousPath
}

& $Compiler --target=x86_64-w64-windows-gnu -std=c++17 -O2 -Wall -Wextra -Wformat `
    -DUNICODE -D_UNICODE -DNOMINMAX -DWIN32_LEAN_AND_MEAN -municode -mwindows -static `
    $source $sinkSource $rendererSource $resourceObject -o $output `
    -lole32 -loleaut32 -lstrmiids -luser32 -lgdi32 -lshell32 -ld3d11 -ldxgi -ld3dcompiler_47 -luuid
if ($LASTEXITCODE -ne 0) {
    throw "El compilador terminó con código $LASTEXITCODE."
}

Write-Output $output
