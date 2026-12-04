---
name: verify-build-and-probe
description: >-
  Provides exact reproducible commands to compile ReCapture, verify code signing and
  resources, and capture video/audio/CPU/RSS probe metrics on macOS and Windows 11
  without regressions against baseline-v1.0.2.
---

# Verify Build & Probe Metrics

Run these procedures after code changes on the corresponding platform. Record observed metrics in `ESTADO_ACTUALIZACION.md` and compare against `baseline-v1.0.2`.

## macOS (Apple Silicon)

### 1. Build & Signature Verification
```bash
# Build main viewer bundle
./macos/build-probe.sh --viewer
codesign --verify --deep --strict build/macos/ReCapture.app

# Build USB diagnostic probe bundle (when capture tools changed)
./macos/build-probe.sh
codesign --verify --deep --strict "build/macos/ReCapture Probe.app"
```

### 2. Stream Telemetry & Joint Process Resource Sampling (`ReCapture` + `start` + `demux`)
In the current multi-process baseline (`baseline-v1.0.2`), `ReCapture` spawns helper processes `start` and `demux` from `ReCapture.app/Contents/Resources/hd60s/`. Always sample **all three processes together** so total CPU and resident memory reflect the real architecture cost (in single-process phases later, `start`/`demux` lines naturally report `0` until removed):

```bash
mkdir -p build/metrics
log stream --style compact --predicate 'subsystem == "com.techgallo.recapture.viewer"' \
  > build/metrics/macos-oslog.txt &
LOG_PID=$!

open build/macos/ReCapture.app
sleep 5

# 180 samples x 10s = 30 min (use 6 samples x 10s = 60s for quick smoke checks)
SAMPLES=180
for i in $(seq 1 "$SAMPLES"); do
  ts=$(date +%H:%M:%S)
  pids=$(pgrep -x 'ReCapture|start|demux' | tr '\n' ',' | sed 's/,$//')
  if [ -n "$pids" ]; then
    ps -o pid=,%cpu=,rss=,comm= -p "$pids" | awk -v t="$ts" '
      {
        cpu += $2; rss += $3;
        n = split($4, p, "/"); cmd = p[n];
        detail = detail (detail ? " " : "") cmd "(" $1 "):" $2 "%/" sprintf("%.1fMiB", $3/1024);
      }
      END {
        printf "%s TOTAL cpu=%.1f%% rss=%.1fMiB | %s\n", t, cpu, rss/1024, detail;
      }'
  else
    printf "%s TOTAL cpu=0.0%% rss=0.0MiB | (not running)\n" "$ts"
  fi
  sleep 10
done > build/metrics/macos-resources.txt

kill "$LOG_PID"
```

**Pass criteria (macOS):**
- Zero build warnings/errors and `codesign --verify --deep --strict` exits `0`.
- `macos-oslog.txt` reports ~`60.0 fps`, zero sustained `vaciados` (underruns) or `desbordamientos` (overruns), and stable RSS after warm-up.

---

## Windows 11 (x64 / ARM64 with `llvm-mingw`)

### 1. Build
```powershell
.\build.ps1
```

### 2. Reproducible Probe (`--probe 25` & `--monitor`)
Close any running `ReCapture.exe` and `4K Capture Utility` instances first:

```powershell
New-Item -ItemType Directory -Force -Path .\build\metrics | Out-Null
$probeLog = '.\build\metrics\windows-probe25.log'
Start-Process -FilePath .\build\ReCapture.exe -ArgumentList '--probe', '25' -Wait -RedirectStandardOutput $probeLog
Get-Content -LiteralPath $probeLog
```

For interactive window validation plus telemetry, run:
```powershell
.\build\ReCapture.exe --monitor 25
```

For 30-minute sustained baseline/validation:
```powershell
$probe1800 = '.\build\metrics\windows-probe1800.log'
Start-Process -FilePath .\build\ReCapture.exe -ArgumentList '--probe', '1800' -Wait -RedirectStandardOutput $probe1800
Get-Content -LiteralPath $probe1800
```

**Pass criteria (Windows):**
- `Descartados en el renderizador: 0` and `Peor intervalo de aproximadamente 1 s` >= `59.0 fps` at 1080p60.
- `Interrupciones de audio: 0` and `Silencio insertado (ms): 0`.
- From **Subfase 1.2** onward: verify `Hardware: Independent Flip` (fullscreen) and `Hardware Composed: Independent Flip` (windowed) in **Intel PresentMon**.
