# Estado de Actualización — ReCapture

> Rastreador vivo (patrón Blackboard) de la evolución descrita en [plan_Actualizacion.md](plan_Actualizacion.md). Toda sesión de trabajo debe leer este archivo al abrir una subfase y actualizarlo al cerrarla.

---

## 1. Estado Actual

- **Rama activa:** Rama 1 · Fase 1 — Optimización de latencia extrema y motor de presentación nativo
- **Subfase activa:** **Subfase 1.3 — `macOS ✅ / Windows pendiente`** (Control de energía y resiliencia ante cambios de modo HDMI) — **Subfase 1.1 cerrada ✅ · Subfase 1.2 cerrada ✅**
- **Etiqueta de referencia (solo local):** `baseline-v1.0.2` → commit `bfe2e57` (`v1.0.2`)
  > ⚠️ **No subir `baseline-v1.0.2` ni tags `v*` arbitrarios a `origin`:** [`.github/workflows/release-macos.yml`](.github/workflows/release-macos.yml) escucha `v*` y falla si no coincide con `CFBundleShortVersionString`. Por seguridad adicional, la línea base usa el prefijo `baseline-*` y permanece local.

### Próximos pasos inmediatos

1. ~~Ejecutar en **Mac mini M4** (con HD60 S + PS5 a 1080p60 SDR) la captura de línea base (`ReCapture` + `start` + `demux` + OSLog) y rellenar la Sección 3.~~ *(Completado: `build/metrics/macos-baseline-v1.0.2-*.txt`)*
2. ~~Ejecutar **Subfase 1.1** en macOS y validar métricas en **Mac mini M4**.~~ *(Completado: latencia media `-60,8 %` y CPU `-80,9 %`; ver Sección 3.3 y Walkthrough)*
3. ~~Ejecutar en **Windows 11** el script de verificación de cabeceras `llvm-mingw` (`dxgi1_3.h`, `dxgi1_5.h`, `dcomp.h`, `audioclient.h`, `dwmapi.h`) y la sonda `--probe 25` antes de editar código de la **Subfase 1.2**.~~ *(Completado: cabeceras verificadas sin errores y línea base guardada en `build/metrics/windows-baseline-v1.0.2-probe25.log`; sonda sostenida `--probe 1800` disponible como validación extendida)*
4. ~~Implementar **Subfase 1.2** en Windows 11 y validar `--probe 25`.~~ *(Completado: migración VMR-9/D3D9 → D3D11 + DXGI 1.3+ Flip Discard Waitable `MaxFrameLatency = 1`, `0` descartes y `2,21 ms` latencia media; ver Sección 3.4)*
5. ~~Certificar **`Hardware Composed: Independent Flip`** (ventana) y **`Hardware: Independent Flip`** (pantalla completa sin bordes / `--allow-tearing`) con **Intel PresentMon** para cerrar la **Subfase 1.2**.~~ *(Completado: 100 % `Hardware Composed: Independent Flip` en fullscreen y windowed-allow-tearing, 99,89 % en windowed, 0 `Copy with GPU GDI`, `MsUntilDisplayed = 2,11 ms` con `--allow-tearing` fullscreen en `build/metrics/presentmon-*.csv`)*
6. **Subfase 1.3 (`macOS ✅ / Windows pendiente`):** Control de energía `IOPMLib` (temporizador 10 s) y resiliencia dinámica HDMI en macOS completados (ver Sección 3.5 y Walkthrough). Pendiente implementar `SetThreadExecutionState` + reasignación dinámica HDMI en **Windows 11** y ejecutar sonda sostenida `--probe 1800` de cierre de Fase 1.

---

## 2. Inventario Real del Código Base (`bfe2e57`)

| Plataforma / Área | Archivos clave | Estado técnico auditado en Fase 0 |
| :--- | :--- | :--- |
| **macOS Visor** | `macos/CaptureProbe.swift`, `macos/VideoView.swift`, `macos/AudioPlayback.swift`, `macos/HD60SStream.{h,cpp}`, `macos/Probe-Info.plist` | **Subfase 1.1 cerrada · Subfase 1.3 macOS ✅:** AppKit `NSWindow` + `NSView`/`CAMetalLayer` en hilo `.userInteractive` dedicado (`maximumDrawableCount = 2`, presentación directa + modos `CAMetalDisplayLink` ProMotion); demux USB en proceso con detección dinámica de resolución/Hz y `CVPixelBufferPool` (`IOSurface`, 5 ranuras) reasignable sin reiniciar + `CVMetalTextureCache` (`.gbgr422`); control de energía `IOPMAssertionCreateWithName` (`PreventUserIdleDisplaySleep`) con liberación tras 10 s sin vídeo o ventana minimizada/oculta; audio PCM directo a `AVAudioEngine` con reinicio limpio de índices al cambiar de modo; fullscreen en `Ctrl+F`. |
| **macOS Captura USB** | `macos/vendor/hd60s-arm64/src/{start.cpp,demux.c,hd60s_ids.h,hd60s_ipc.h,init_regs.h,vendor_regs.h}`, `macos/vendor/hd60s-arm64/data/cold-init-replay.txt`, `macos/build-capture.sh`, `macos/build-probe.sh` | Controlador comunitario `adam8113/hd60s-arm64` (`67a16df`, licencia **MIT**). Enumera VID `0x0FD9` y 4 PIDs (`0x004f`, `0x005e`, `0x0074`, `0x0076`), pero `start.cpp` solo ejecuta replay Gen 1 (MST3367). `phaseBulk` (alt 4) existe en `start.cpp` sin integración en el visor. |
| **Windows 11** | `main.cpp`, `dshow_sink.{h,cpp}`, `d3d11_renderer.{h,cpp}`, `build.ps1`, `ReCapture.rc`, `resource.h` | **Subfase 1.2 cerrada ✅:** Win32 STA + filtro sink DirectShow propio (`D3D11VideoSinkFilter`, `YUY2` → buzón atómico 3 ranuras) + hilo D3D11 dedicado + **DXGI 1.3+ `FLIP_DISCARD` (`FRAME_LATENCY_WAITABLE_OBJECT`, `MaxFrameLatency = 1`)** sobre `HWND` principal + shader HLSL `float32` BT.709 (`d3dcompiler_47.dll`) + `--allow-tearing` (`Ctrl+Shift+V`) opcional para VRR en pantalla completa sin bordes (`2,11 ms` `MsUntilDisplayed` en PresentMon); audio **DirectSound (`SetSyncSource(nullptr)`)** intacto. Compila con `llvm-mingw-20261117-ucrt-x86_64` (`-std=c++17`). |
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
| **FPS presentados / Descartes** | _Ver `build/metrics/macos-baseline-v1.0.2-oslog.txt`_ | **`1494` frames en `25,02 s`** (`59,71 fps` medios; peor intervalo ~1 s: **`59,0 fps`**) · **`0` descartes** (`build/metrics/windows-baseline-v1.0.2-probe25.log`, `YUY2 1920x1080 60.00 fps`, salida de vista previa) |
| **Latencia recepción → presentación** | _Ver `build/metrics/macos-baseline-v1.0.2-oslog.txt`_ | N/A (VMR-9; telemetría interna + Intel PresentMon desde Subfase 1.2) |
| **Audio (underruns / overruns / breaks)** | _Ver `build/metrics/macos-baseline-v1.0.2-oslog.txt`_ | **`0` interrupciones**, **`0 ms` silencio insertado**, `1` discontinuidad, último bloque `10 ms`, ajuste reloj `0`, búfer `33 %` (`48000 Hz`, 2 ch, 16 bits) |
| **CPU conjunta (media / pico)** | **52,74 %** media / **60,6 %** pico (de 1 núcleo) — `ReCapture`: 16,35 % (pico 18,2 %), `demux`: 21,32 % (pico 25,0 %), `start`: 15,07 % (pico 17,4 %) | _Pendiente en `--probe 1800` (ref. v1.0 30 min: `0,90 %` de 12 hilos)_ |
| **RAM RSS conjunta (inicio → fin)** | **130,4 MiB** → **112,1 MiB** — `ReCapture`: 98,2 → 81,6 MiB, `demux`: 9,7 → 9,2 MiB (pico 13,2 MiB), `start`: 22,5 → 21,3 MiB | _Pendiente en `--probe 1800` (ref. v1.0 30 min: `244,1–256,9 MiB`)_ |
| **Cabeceras `llvm-mingw` (Subfase 1.2+)** | N/A | **Verificadas sin errores** (`dxgi1_3.h`, `dxgi1_5.h`, `dcomp.h`, `audioclient.h`, `dwmapi.h`) |

### 3.3 Métricas verificadas tras Subfase 1.1 (Mac mini M4, 1080p60 SDR, PS5, 3 min · 18 muestras × 10 s)

| Métrica | `baseline-v1.0.2` | **Subfase 1.1** (`build/metrics/macos-subfase1.1-*.txt`) |
| :--- | :--- | :--- |
| **Procesos estables** | `ReCapture` + `start` + `demux` | **`ReCapture` (1 proceso)**; `start` solo en `bringup` inicial; `demux` eliminado |
| **FPS presentados** | `59,32 fps` media (`55,2 – 60,0 fps`) | **`59,91 fps` media (`59,5 – 60,2 fps`)** · `4` descartes buzón en 10 200 frames (`0,039 %`) |
| **Latencia recepción → presentación** | `32,10 ms` media (`24,0 – 40,4 ms`), pico `78,5 ms` | **`12,58 ms` media (`9,7 – 15,3 ms`), pico `64,8 ms`** (**-60,8 %**) |
| **Audio** | `1` vaciado / `0` desbordamientos | **`0` vaciados / `1` desbordamiento puntual** (sin cortes) |
| **CPU conjunta (media / pico)** | `52,74 %` / `60,6 %` | **`10,07 %` / `12,1 %`** (**-80,9 %**) |
| **RAM RSS conjunta (inicio → fin)** | `130,4 → 112,1 MiB` | **`123,4 → 106,7 MiB`** (estable, sin fugas) |

### 3.4 Métricas verificadas tras Subfase 1.2 (Windows 11, 1080p60 SDR, PS5, `--probe 25`)

| Métrica (`--probe 25`) | `baseline-v1.0.2` (`windows-baseline-v1.0.2-probe25.log`) | **Subfase 1.2** (`build/metrics/windows-subfase1.2-probe25.log`) |
| :--- | :--- | :--- |
| **Renderizador / Presentación** | VMR-9 / D3D9 (`VMR9Mode_Windowless`) | **D3D11 + DXGI `FlipDiscard`**, `MaxFrameLatency=1`, `BufferCount=2`, `AllowTearing=0 (soportado=1)` |
| **Duración / FPS peor intervalo ~1 s** | `25,02 s` · `59,0 fps` | **`25,00 s` · `59,0 fps`** |
| **Fotogramas recibidos / presentados** | `1494` presentados | **`1495` recibidos / `1495` presentados** |
| **Descartados en el renderizador** | `0` | **`0`** |
| **Latencia recepción → presentación** | N/A (VMR-9) | **`2,21 ms` media · `11,54 ms` máximo** |
| **Audio (`Interrupciones` / `Silencio ms`)** | `0` / `0 ms` (`1` discontinuidad, búfer `33 %`) | **`0` / `0 ms`** (`1` discontinuidad, búfer `34 %`) |
| **Certificación Intel PresentMon** | N/A | **`Hardware Composed: Independent Flip`** (`100 %` en fullscreen `1798/1798`, fullscreen+tearing `1799/1799` y windowed+tearing `1798/1798`; `99,89 %` en windowed `1795/1797` con `2` transitorios `Composed: Flip`; **`0` `Copy with GPU GDI`**, **`0` `Dropped`**). Con `--allow-tearing` fullscreen: `SyncInterval=0`, `AllowsTearing=1`, `MsUntilDisplayed = 2,11 ms` media (`3,44 ms` máx.), `MsInPresentAPI = 0,08 ms` (`build/metrics/presentmon-*.csv`) |

### 3.5 Métricas verificadas tras Subfase 1.3 — macOS (Mac mini M4, 1080p60 SDR, PS5, 2 min · 12 muestras × 10 s)

| Métrica | Subfase 1.1 | **Subfase 1.3 macOS** (`build/metrics/macos-subfase1.3-*.txt`) |
| :--- | :--- | :--- |
| **FPS presentados / Descartes buzón** | `59,91 fps` · `4` descartes (`0,039 %`) | **`59,92 fps`** (`59,4 – 60,3 fps`) · **`4` descartes en 7 200 frames (`0,056 %`)** |
| **Latencia recepción → presentación** | `12,58 ms` media (`9,7 – 15,3 ms`), pico `64,8 ms` | **`19,19 ms` media** (`13,2 – 33,2 ms`), pico `63,8 ms` *(A/B frente a `HEAD` `92c0ac0` en el mismo escritorio con Firefox `video-playing` activo: **`18,98 ms`** → `+0,21 ms`, sin regresión de código)* |
| **Audio** | `0` vaciados / `1` desbordamiento | **`0` vaciados / `0` desbordamientos** (`5 762 560` muestras/canal a `48 kHz` en 1080p60; verificado también en vivo a `720p60`: detección automática `24 000 Hz`, `954 368` muestras/canal, `0` vaciados) |
| **CPU conjunta (media / pico)** | `10,07 %` / `12,1 %` | **`10,28 %` / `11,0 %`** |
| **RAM RSS** | `123,4 → 106,7 MiB` | **`123,7 → 120,7 MiB`** (estable) |
| **Aserciones de energía (`pmset -g assertions`)** | `ProcessInfo.beginActivity` | **`IOPMAssertionCreateWithName` (`PreventUserIdleDisplaySleep`)**: adquirida en ~45 ms solo con señal + ventana visible + fotogramas válidos; liberada tras **10 s** al minimizar/ocultar o sin señal; recuperada al instante al restaurar; `0` aserciones al salir *(test sintético multi-resolución incluyendo `1080i` Campo 1/2 `0x80`/`0xAB` + `0xC7`/`0xEC`: `PASS frames=84 formats=3 audio1080i=15 totalAudio=113`)* |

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
| `2026-12-04` | **Windows 11: Filtro sink COM propio (`D3D11VideoSinkFilter`) + SwapChain sobre `HWND` principal** | Evita `qedit.h`/`ISampleGrabber` obsoletos y elimina el `HWND` hijo `ReCaptureVideo` para habilitar `Independent Flip`; al salir de `Playing`, el SwapChain se destruye (`ClearState`/`Flush`/`InvalidateRect`) devolviendo el control limpio a GDI. |
| `2026-12-04` | **Windows 11: Precalentamiento D3D11/HLSL antes de `control->Run()` + `d3dcompiler_47.dll`** | Compilar los shaders HLSL `float32` BT.709 en el arranque del hilo D3D11 antes de abrir el grafo DirectShow elimina 1 descarte inicial en buzón y evita `110 ms` de silencio en DirectSound al iniciar la reproducción. |
| `2026-12-04` | **Windows 11: `ALLOW_TEARING` (VRR) opt-in (`--allow-tearing` / `Ctrl+Shift+V`)** | Mantiene `BufferCount=2` + VSync en ventana por defecto y reserva `BufferCount=3` + `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING` exclusivamente para pantalla completa sin bordes cuando el usuario lo activa y el hardware lo soporta. |
| `2026-12-05` | **macOS: Aserción `IOKit` `PreventUserIdleDisplaySleep` por flanco + temporizador de 10 s** | Reemplaza `ProcessInfo.beginActivity` por `IOPMAssertionCreateWithName`/`IOPMAssertionRelease` ligado a señal activa + ventana visible/no minimizada/no oculta + fotogramas válidos recientes (notificación por flanco para `0` despertares extras a 60 fps), liberando tras 10 s y recuperando al primer fotograma válido. Nota: `coreaudiod` retiene `PreventUserIdleSystemSleep` mientras `AVAudioEngine` siga activo en espera (se abordará en Subfase 2.3 AUHAL). |
| `2026-12-05` | **macOS: `CVPixelBufferPool` en `HD60SStream`, SAV Campo 1/2 (`1080i`) y remuestreo PCM adaptativo (`48/24 kHz`)** | Mueve la propiedad del pool `IOSurface` a `HD60SStreamSession` con sondeo de ancho (`ProbeWidth`, 8 líneas), confirmación de altura en borrado vertical (`0xAB`/`0xEC`, 2 frames) y soporte de marcadores BT.656 de campo 2 (`0xC7`/`0xEC`); excluye Gen 2 (`0x0076`) de CSC; `VideoRenderer` posee `drawableSize` y drena mediante barrera FIFO sin retener `MTLCommandBuffer`; `AudioBuffer` detecta la frecuencia PCM entrante (`24 000 Hz` en `720p60`/`1080i` a `74,25 MHz` frente a `48 000 Hz` en `1080p60`) y reescala sin reiniciar `AVAudioEngine`. |

---

## 5. Registro de Auditorías y Walkthroughs

- **Fase 0 — Auditoría Forense:** Artifact `auditoria_fase0.md` (estado `bfe2e57` / `baseline-v1.0.2`).
- **Subfase 1.1 — Optimización Metal / Zero-Copy macOS:** Artifact [`walkthrough.md`](file:///Users/ggallo/.gemini/antigravity/brain/bc379904-a8c3-45fe-8da6-474c552d1449/walkthrough.md) · Métricas en `build/metrics/macos-subfase1.1-{oslog,resources}.txt`.
- **Subfase 1.2 — Migración D3D11 + DXGI 1.3+ Flip Discard (Windows 11):** Artifact [`walkthrough.md`](file:///C:/Users/GGA09/.gemini/antigravity/brain/8cf8d803-dcd4-401c-8c26-3b7f967bce0d/walkthrough.md) · Métricas en `build/metrics/windows-subfase1.2-probe25.log` y `build/metrics/presentmon-*.csv`.
- **Subfase 1.3 — Control de energía y resiliencia HDMI (macOS ✅ / Windows pendiente):** Artifact [`walkthrough.md`](file:///Users/ggallo/.gemini/antigravity/brain/999e696b-9efc-443f-aa8e-8b5418d16139/walkthrough.md) · Métricas en `build/metrics/macos-subfase1.3-{oslog,resources}.txt`.
