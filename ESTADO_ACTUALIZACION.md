# Estado de Actualización — ReCapture

> Rastreador vivo (patrón Blackboard) de la evolución descrita en [plan_Actualizacion.md](plan_Actualizacion.md). Toda sesión de trabajo debe leer este archivo al abrir una subfase y actualizarlo al cerrarla.

---

## 1. Estado Actual

- **Rama activa:** Fase 0 — Auditoría forense y línea base (previa a Rama 1)
- **Subfase activa:** `0.1 / 0.2 / 0.3` (Auditoría forense del código y contexto persistente completados; pendiente captura física de línea base 30 min y chequeo de cabeceras `llvm-mingw` antes de abrir **Subfase 1.1**)
- **Etiqueta de referencia (solo local):** `baseline-v1.0.2` → commit `bfe2e57` (`v1.0.2`)
  > ⚠️ **No subir `baseline-v1.0.2` ni tags `v*` arbitrarios a `origin`:** [`.github/workflows/release-macos.yml`](.github/workflows/release-macos.yml) escucha `v*` y falla si no coincide con `CFBundleShortVersionString`. Por seguridad adicional, la línea base usa el prefijo `baseline-*` y permanece local.

### Próximos pasos inmediatos (bloqueantes para abrir Subfase 1.1)
1. Ejecutar en **Mac mini M4** (con HD60 S + PS5 a 1080p60 SDR) la captura de línea base de 30 min (`ReCapture` + `start` + `demux` + OSLog) y rellenar la Sección 3.
2. Ejecutar en **Windows 11** el script de verificación de cabeceras `llvm-mingw` (`dxgi1_3.h`, `dxgi1_5.h`, `dcomp.h`, `audioclient.h`, `dwmapi.h`) y las sondas `--probe 25` / `--probe 1800`.
3. Iniciar **Subfase 1.1** (macOS: `IOSurface`/`CVMetalTextureCache`, `maximumDrawableCount = 2`, `CAMetalDisplayLink`).

---

## 2. Inventario Real del Código Base (`bfe2e57`)

| Plataforma / Área | Archivos clave | Estado técnico auditado en Fase 0 |
| :--- | :--- | :--- |
| **macOS Visor** | `macos/CaptureProbe.swift`, `macos/VideoView.swift`, `macos/AudioPlayback.swift`, `macos/Probe-Info.plist` | AppKit `NSWindow` + `MTKView` (`isPaused = true`, `draw()` en `@MainActor` vía `DispatchQueue.main.async`), `maximumDrawableCount = 3`, `texture.replace` sobre `.shared` (`7–8` copias CPU/pipe por frame), shader MSL inline con realce `detail` + curva de luma `0.28 * luma * (1 - luma)`, `AVAudioEngine` (salida fija predeterminada), fullscreen en `Ctrl+F`. **No usa `CVDisplayLink`.** |
| **macOS Captura USB** | `macos/vendor/hd60s-arm64/src/{start.cpp,demux.c,hd60s_ids.h,hd60s_ipc.h,init_regs.h,vendor_regs.h}`, `macos/vendor/hd60s-arm64/data/cold-init-replay.txt`, `macos/build-capture.sh`, `macos/build-probe.sh` | Controlador comunitario `adam8113/hd60s-arm64` (`67a16df`, licencia **MIT**). Enumera VID `0x0FD9` y 4 PIDs (`0x004f`, `0x005e`, `0x0074`, `0x0076`), pero `start.cpp` solo ejecuta replay Gen 1 (MST3367). `phaseBulk` (alt 4) existe en `start.cpp` sin integración en el visor. |
| **Windows 11** | `main.cpp`, `build.ps1`, `ReCapture.rc`, `resource.h` | Win32 STA + **DirectShow + VMR-9 (`VMR9Mode_Windowless` / D3D9)** + **DirectSound (`SetSyncSource(nullptr)`)**. Sin D3D11/DXGI, sin `PerMonitorV2`, sin DirectComposition ni control de volumen propio, sin `SetThreadExecutionState`. Compila con `llvm-mingw-20261117-ucrt-x86_64` (`-std=c++17`). |
| **CI/CD & Docs** | `.github/workflows/release-macos.yml`, `PLAN.md`, `README.md`, `plan_Actualizacion.md` | Release automatizado en tag `v*` (Windows x64 + macOS arm64 ad-hoc). `AGENTS.md`, `.agents/rules/*.md` y `.agents/skills/*/SKILL.md` activos. |

---

## 3. Tabla de Métricas Base (`baseline-v1.0.2`)

### 3.1 Histórico previo de referencia (`PLAN.md` · Windows 11 v1.0, 30 min a 1080p60)
- **Duración:** `1800,16 s` · **Presentados:** `107 897` (`59,94 fps`) · **Descartes renderizador:** `0`
- **Audio:** `0` interrupciones, `0 ms` silencio insertado, `1` discontinuidad de entrada
- **Recursos:** `0,90 %` CPU media (12 hilos), `244,1–256,9 MiB` RAM residente, `13–14 %` GPU

### 3.2 Línea base oficial `baseline-v1.0.2` (pendiente de captura en hardware)

| Métrica (1080p60 SDR, PS5) | macOS (`ReCapture` + `start` + `demux`, 30 min) | Windows 11 (`--probe 25` / `--probe 1800`) |
| :--- | :--- | :--- |
| **FPS presentados / Descartes** | _Pendiente (OSLog `com.techgallo.recapture.viewer`)_ | _Pendiente (`--probe 25` y `--probe 1800`)_ |
| **Latencia recepción → presentación** | _Pendiente (media / máx ms en OSLog)_ | N/A (VMR-9; PresentMon desde Subfase 1.2) |
| **Audio (underruns / overruns / breaks)** | _Pendiente (`vaciados` / `desbordamientos`)_ | _Pendiente (`Interrupciones` / `Silencio ms`)_ |
| **CPU conjunta (media / pico)** | _Pendiente (`ReCapture` + `start` + `demux`)_ | _Pendiente_ |
| **RAM RSS conjunta (inicio → fin)** | _Pendiente (`ReCapture` + `start` + `demux`)_ | _Pendiente_ |
| **Cabeceras `llvm-mingw` (Subfase 1.2+)** | N/A | _Pendiente de verificación en Windows 11_ |

---

## 4. Decisiones Arquitectónicas Registradas

| Fecha | Decisión | Justificación |
| :--- | :--- | :--- |
| `2026-12-04` | **Núcleo compatible con licencia permisiva (MIT/Apache-2.0)** | `macos/vendor/hd60s-arm64` verificado como MIT. Prohibición estricta de código GPL/AGPL en el núcleo; carga dinámica para DeckLink 12+, Magewell y NDI 6. |
| `2026-12-04` | **Etiqueta baseline local `baseline-v1.0.2`** | Evita que un `git push --tags` accidental dispare `.github/workflows/release-macos.yml` (que escucha `v*`). |
| `2026-12-04` | **Sin `.agents/hooks.json` ni `.agents/workflows/`** | Evitar latencia síncrona por llamada y fricción `sh -c`/`cmd /c` entre macOS y Windows; `.agents/workflows/` está deprecado en favor de `.agents/skills/`. |
| `2026-12-04` | **Medición conjunta macOS (`ReCapture` + `start` + `demux`)** | El visor actual delega USB y demux a dos subprocesos; medir solo `ReCapture` ocultaría el coste real de CPU/RAM previo a la optimización. |

---

## 5. Registro de Auditorías y Walkthroughs

- **Fase 0 — Auditoría Forense:** Artifact `auditoria_fase0.md` (estado `bfe2e57` / `baseline-v1.0.2`).
- **Subfase 1.1+:** _Pendiente (cada subfase cerrada añadirá aquí su Walkthrough y métricas)._
