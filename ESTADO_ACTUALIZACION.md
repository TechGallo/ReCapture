# Estado de Actualización — ReCapture

> Rastreador vivo (patrón Blackboard) de la evolución descrita en [plan_Actualizacion.md](plan_Actualizacion.md). Toda sesión de trabajo debe leer este archivo al abrir una subfase y actualizarlo al cerrarla.

---

## 1. Estado Actual

- **Rama activa:** Rama 1 · Fase 1 — Optimización de latencia extrema y motor de presentación nativo
- **Subfase activa:** **Subfase 1.2** (Windows 11: DXGI Flip Discard + SwapChain esperable `MaxFrameLatency = 1`) — **Subfase 1.1 cerrada ✅**
- **Etiqueta de referencia (solo local):** `baseline-v1.0.2` → commit `bfe2e57` (`v1.0.2`)
  > ⚠️ **No subir `baseline-v1.0.2` ni tags `v*` arbitrarios a `origin`:** [`.github/workflows/release-macos.yml`](.github/workflows/release-macos.yml) escucha `v*` y falla si no coincide con `CFBundleShortVersionString`. Por seguridad adicional, la línea base usa el prefijo `baseline-*` y permanece local.

### Próximos pasos inmediatos (bloqueantes para abrir Subfase 1.2)

1. ~~Ejecutar en **Mac mini M4** (con HD60 S + PS5 a 1080p60 SDR) la captura de línea base (`ReCapture` + `start` + `demux` + OSLog) y rellenar la Sección 3.~~ *(Completado: `build/metrics/macos-baseline-v1.0.2-*.txt`)*
2. ~~Ejecutar **Subfase 1.1** en macOS y validar métricas en **Mac mini M4**.~~ *(Completado: latencia media `-60,8 %` y CPU `-80,9 %`; ver Sección 3.3 y Walkthrough)*
3. Ejecutar en **Windows 11** el script de verificación de cabeceras `llvm-mingw` (`dxgi1_3.h`, `dxgi1_5.h`, `dcomp.h`, `audioclient.h`, `dwmapi.h`) y las sondas `--probe 25` / `--probe 1800` antes de editar código de la **Subfase 1.2**.

---

## 2. Inventario Real del Código Base (`bfe2e57`)

| Plataforma / Área | Archivos clave | Estado técnico auditado en Fase 0 |
| :--- | :--- | :--- |
| **macOS Visor** | `macos/CaptureProbe.swift`, `macos/VideoView.swift`, `macos/AudioPlayback.swift`, `macos/HD60SStream.{h,cpp}`, `macos/Probe-Info.plist` | **Subfase 1.1 cerrada:** AppKit `NSWindow` + `NSView`/`CAMetalLayer` en hilo `.userInteractive` dedicado fuera de `@MainActor`; demux USB en proceso directo a `CVPixelBuffer`/`IOSurface` (`CVPixelBufferPool` 5 ranuras) + `CVMetalTextureCache` (`.gbgr422`, 0 copias GPU); presentación directa (`maximumDrawableCount = 2`, `12,58 ms` media) + modos `CAMetalDisplayLink` ProMotion (`60`/`120 Hz`); audio PCM directo a `AVAudioEngine` (sin FIFO); fullscreen en `Ctrl+F`. |
| **macOS Captura USB** | `macos/vendor/hd60s-arm64/src/{start.cpp,demux.c,hd60s_ids.h,hd60s_ipc.h,init_regs.h,vendor_regs.h}`, `macos/vendor/hd60s-arm64/data/cold-init-replay.txt`, `macos/build-capture.sh`, `macos/build-probe.sh` | Controlador comunitario `adam8113/hd60s-arm64` (`67a16df`, licencia **MIT**). Enumera VID `0x0FD9` y 4 PIDs (`0x004f`, `0x005e`, `0x0074`, `0x0076`), pero `start.cpp` solo ejecuta replay Gen 1 (MST3367). `phaseBulk` (alt 4) existe en `start.cpp` sin integración en el visor. |
| **Windows 11** | `main.cpp`, `build.ps1`, `ReCapture.rc`, `resource.h` | Win32 STA + **DirectShow + VMR-9 (`VMR9Mode_Windowless` / D3D9)** + **DirectSound (`SetSyncSource(nullptr)`)**. Sin D3D11/DXGI, sin `PerMonitorV2`, sin DirectComposition ni control de volumen propio, sin `SetThreadExecutionState`. Compila con `llvm-mingw-20261117-ucrt-x86_64` (`-std=c++17`). |
| **CI/CD & Docs** | `.github/workflows/release-macos.yml`, `PLAN.md`, `README.md`, `plan_Actualizacion.md` | Release automatizado en tag `v*` (Windows x64 + macOS arm64 ad-hoc). `AGENTS.md`, `.agents/rules/*.md` y `.agents/skills/*/SKILL.md` activos. |

---

## 3. Tabla de Métricas Base (`baseline-v1.0.2`)

### 3.1 Histórico previo de referencia (`PLAN.md` · Windows 11 v1.0, 30 min a 1080p60)
- **Duración:** `1800,16 s` · **Presentados:** `107 897` (`59,94 fps`) · **Descartes renderizador:** `0`
- **Audio:** `0` interrupciones, `0 ms` silencio insertado, `1` discontinuidad de entrada
- **Recursos:** `0,90 %` CPU media (12 hilos), `244,1–256,9 MiB` RAM residente, `13–14 %` GPU

### 3.2 Línea base oficial `baseline-v1.0.2` (capturada en hardware)

| Métrica (1080p60 SDR, PS5) | macOS (`ReCapture` + `start` + `demux`, 3 min · 18 muestras) | Windows 11 (`--probe 25` / `--probe 1800`) |
| :--- | :--- | :--- |
| **FPS presentados / Descartes** | _Ver `build/metrics/macos-baseline-v1.0.2-oslog.txt`_ | _Pendiente (`--probe 25` y `--probe 1800`)_ |
| **Latencia recepción → presentación** | _Ver `build/metrics/macos-baseline-v1.0.2-oslog.txt`_ | N/A (VMR-9; PresentMon desde Subfase 1.2) |
| **Audio (underruns / overruns / breaks)** | _Ver `build/metrics/macos-baseline-v1.0.2-oslog.txt`_ | _Pendiente (`Interrupciones` / `Silencio ms`)_ |
| **CPU conjunta (media / pico)** | **52,74 %** media / **60,6 %** pico (de 1 núcleo) — `ReCapture`: 16,35 % (pico 18,2 %), `demux`: 21,32 % (pico 25,0 %), `start`: 15,07 % (pico 17,4 %) | _Pendiente_ |
| **RAM RSS conjunta (inicio → fin)** | **130,4 MiB** → **112,1 MiB** — `ReCapture`: 98,2 → 81,6 MiB, `demux`: 9,7 → 9,2 MiB (pico 13,2 MiB), `start`: 22,5 → 21,3 MiB | _Pendiente_ |
| **Cabeceras `llvm-mingw` (Subfase 1.2+)** | N/A | _Pendiente de verificación en Windows 11_ |

### 3.3 Métricas verificadas tras Subfase 1.1 (Mac mini M4, 1080p60 SDR, PS5, 3 min · 18 muestras × 10 s)

| Métrica | `baseline-v1.0.2` | **Subfase 1.1** (`build/metrics/macos-subfase1.1-*.txt`) |
| :--- | :--- | :--- |
| **Procesos estables** | `ReCapture` + `start` + `demux` | **`ReCapture` (1 proceso)**; `start` solo en `bringup` inicial; `demux` eliminado |
| **FPS presentados** | `59,32 fps` media (`55,2 – 60,0 fps`) | **`59,91 fps` media (`59,5 – 60,2 fps`)** · `4` descartes buzón en 10 200 frames (`0,039 %`) |
| **Latencia recepción → presentación** | `32,10 ms` media (`24,0 – 40,4 ms`), pico `78,5 ms` | **`12,58 ms` media (`9,7 – 15,3 ms`), pico `64,8 ms`** (**-60,8 %**) |
| **Audio** | `1` vaciado / `0` desbordamientos | **`0` vaciados / `1` desbordamiento puntual** (sin cortes) |
| **CPU conjunta (media / pico)** | `52,74 %` / `60,6 %` | **`10,07 %` / `12,1 %`** (**-80,9 %**) |
| **RAM RSS conjunta (inicio → fin)** | `130,4 → 112,1 MiB` | **`123,4 → 106,7 MiB`** (estable, sin fugas) |

---

## 4. Decisiones Arquitectónicas Registradas

| Fecha | Decisión | Justificación |
| :--- | :--- | :--- |
| `2026-12-04` | **Núcleo compatible con licencia permisiva (MIT/Apache-2.0)** | `macos/vendor/hd60s-arm64` verificado como MIT. Prohibición estricta de código GPL/AGPL en el núcleo; carga dinámica para DeckLink 12+, Magewell y NDI 6. |
| `2026-12-04` | **Etiqueta baseline local `baseline-v1.0.2`** | Evita que un `git push --tags` accidental dispare `.github/workflows/release-macos.yml` (que escucha `v*`). |
| `2026-12-04` | **Sin `.agents/hooks.json` ni `.agents/workflows/`** | Evitar latencia síncrona por llamada y fricción `sh -c`/`cmd /c` entre macOS y Windows; `.agents/workflows/` está deprecado en favor de `.agents/skills/`. |
| `2026-12-04` | **Medición conjunta macOS (`ReCapture` + `start` + `demux`)** | El visor actual delega USB y demux a dos subprocesos; medir solo `ReCapture` ocultaría el coste real de CPU/RAM previo a la optimización. |
| `2026-12-04` | **Motor HD60 S en proceso (`HD60SStream`) + `CVPixelBufferPool` (`IOSurface`)** | Elimina los pipes de 249 MB/s, `demux` y `texture.replace`, reduciendo de 8 copias CPU/pipe a 1 única copia de desenmarcado USB→`IOSurface` y 0 copias GPU vía `CVMetalTextureCache` (`.gbgr422`). |
| `2026-12-04` | **Hilo Metal dedicado: Directo (`maxDrawables=2`) por defecto + `CAMetalDisplayLink` para ProMotion** | Medido en Mac mini M4 (monitor 60 Hz): `CAMetalDisplayLink` en ventana agenda siempre `+49,8 ms` (3 VSyncs) y con `maxDrawables=2`/`latency=1` sufre inanición (`54,9 fps`). La presentación directa en hilo dedicado mantiene `59,91 fps` con `12,58 ms` media, reservando `CAMetalDisplayLink` (`maxDrawables=3`) bajo demanda para perfiles ProMotion 60/120 Hz. |

---

## 5. Registro de Auditorías y Walkthroughs

- **Fase 0 — Auditoría Forense:** Artifact `auditoria_fase0.md` (estado `bfe2e57` / `baseline-v1.0.2`).
- **Subfase 1.1 — Optimización Metal / Zero-Copy macOS:** Artifact [`walkthrough.md`](file:///Users/ggallo/.gemini/antigravity/brain/bc379904-a8c3-45fe-8da6-474c552d1449/walkthrough.md) · Métricas en `build/metrics/macos-subfase1.1-{oslog,resources}.txt`.
- **Subfase 1.2+:** _Pendiente (cada subfase cerrada añadirá aquí su Walkthrough y métricas)._
