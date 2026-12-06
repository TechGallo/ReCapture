param(
    [string]$Compiler = "$env:LOCALAPPDATA/ReCapture/toolchain/llvm-mingw-20261117-ucrt-x86_64/bin/clang++.exe",
    [string]$ResourceCompiler = '',
    [ValidateSet('x64', 'arm64')][string]$Arch = 'x64'
)

$ErrorActionPreference = 'Stop'
$buildDirectory = Join-Path $PSScriptRoot 'build'
$source = Join-Path $PSScriptRoot 'main.cpp'
$sinkSource = Join-Path $PSScriptRoot 'dshow_sink.cpp'
$rendererSource = Join-Path $PSScriptRoot 'd3d11_renderer.cpp'
$prefsSource = Join-Path $PSScriptRoot 'viewer_prefs.cpp'
$layoutSource = Join-Path $PSScriptRoot 'overlay_layout.cpp'
$audioRingSource = Join-Path $PSScriptRoot 'audio_ring_buffer.cpp'
$wasapiSource = Join-Path $PSScriptRoot 'wasapi_audio.cpp'
$hd60sSource = Join-Path $PSScriptRoot 'hd60s_device.cpp'
$winusbProtoSource = Join-Path $PSScriptRoot 'hd60s_winusb_protocol.cpp'
$winusbBackendSource = Join-Path $PSScriptRoot 'hd60s_winusb_backend.cpp'
$resourceSource = Join-Path $PSScriptRoot 'ReCapture.rc'

if ($Arch -eq 'arm64') {
    $clangTarget = 'aarch64-w64-windows-gnu'
    $windresTarget = 'aarch64-w64-mingw32'
    $resourceObject = Join-Path $buildDirectory 'ReCapture-arm64.res.o'
    $output = Join-Path $buildDirectory 'ReCapture-arm64.exe'
} else {
    $clangTarget = 'x86_64-w64-windows-gnu'
    $windresTarget = 'pe-x86-64'
    $resourceObject = Join-Path $buildDirectory 'ReCapture.res.o'
    $output = Join-Path $buildDirectory 'ReCapture.exe'
}

$compilerDirectory = Split-Path -Parent $Compiler
if (-not $ResourceCompiler) {
    if ($Arch -eq 'arm64') {
        $candidates = @(
            'aarch64-w64-mingw32-windres.exe',
            'llvm-windres.exe',
            'windres.exe',
            'aarch64-w64-mingw32-windres',
            'llvm-windres',
            'windres'
        )
    } else {
        $candidates = @(
            'x86_64-w64-mingw32-windres.exe',
            'llvm-windres.exe',
            'windres.exe',
            'x86_64-w64-mingw32-windres',
            'llvm-windres',
            'windres'
        )
    }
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
    & $ResourceCompiler --target=$windresTarget -O coff -I $PSScriptRoot -i $resourceSource -o $resourceObject
    if ($LASTEXITCODE -ne 0) {
        throw "El compilador de recursos terminó con código $LASTEXITCODE."
    }
} finally {
    $env:PATH = $previousPath
}

& $Compiler --target=$clangTarget -std=c++17 -O2 -Wall -Wextra -Wformat `
    -DUNICODE -D_UNICODE -DNOMINMAX -DWIN32_LEAN_AND_MEAN -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -municode -mwindows -static `
    $source $sinkSource $rendererSource $prefsSource $layoutSource $audioRingSource $wasapiSource $hd60sSource $winusbProtoSource $winusbBackendSource $resourceObject -o $output `
    -lole32 -loleaut32 -lstrmiids -luser32 -lgdi32 -lshell32 -ladvapi32 -ld3d11 -ldxgi -ld3dcompiler_47 -ldcomp -ld2d1 -ldwrite -ldwmapi -lavrt -lmmdevapi -lpropsys -lsetupapi -lcfgmgr32 -lwinusb -luuid
if ($LASTEXITCODE -ne 0) {
    throw "El compilador terminó con código $LASTEXITCODE."
}

Write-Output $output
