# Estado de Actualización — ReCapture

> Rastreador vivo (patrón Blackboard) de la evolución descrita en [plan_Actualizacion.md](plan_Actualizacion.md). Toda sesión de trabajo debe leer este archivo al abrir una subfase y actualizarlo al cerrarla.

---

## 1. Estado Actual

- **Rama activa:** Rama 1 · Fase 3 — Endurecimiento específico de la HD60 S y cierre de la Rama 1
- **Subfase activa:** **Subfase 3.1 — `macOS ✅ / Windows pendiente`** (Subfase 2.3 Windows recién cerrada ✅ → **Fase 2 cerrada en ambas plataformas**; siguiente en Windows 11: Subfase 3.1 `IKsPropertySet` 3,5 mm + diagnóstico) · **Cerradas:** Subfase 1.1 ✅, Subfase 1.2 ✅, Subfase 1.3 ✅ (`macOS ✅ / Windows ✅` — **Fase 1 cerrada**), Subfase 2.1 macOS ✅, Subfase 2.2 Windows ✅, Subfase 2.3 ✅ (`macOS ✅ / Windows ✅` — **Fase 2 cerrada**), Subfase 3.1 macOS ✅
- **Etiqueta de referencia (solo local):** `baseline-v1.0.2` → commit `bfe2e57` (`v1.0.2`)
  > ⚠️ **No subir `baseline-v1.0.2` ni tags `v*` arbitrarios a `origin`:** [`.github/workflows/release-macos.yml`](.github/workflows/release-macos.yml) escucha `v*` y falla si no coincide con `CFBundleShortVersionString`. Por seguridad adicional, la línea base usa el prefijo `baseline-*` y permanece local.

### Próximos pasos inmediatos

1. ~~Ejecutar en **Mac mini M4** (con HD60 S + PS5 a 1080p60 SDR) la captura de línea base (`ReCapture` + `start` + `demux` + OSLog) y rellenar la Sección 3.~~ *(Completado: `build/metrics/macos-baseline-v1.0.2-*.txt`)*
2. ~~Ejecutar **Subfase 1.1** en macOS y validar métricas en **Mac mini M4**.~~ *(Completado: latencia media `-60,8 %` y CPU `-80,9 %`; ver Sección 3.3 y Walkthrough)*
3. ~~Ejecutar en **Windows 11** el script de verificación de cabeceras `llvm-mingw` (`dxgi1_3.h`, `dxgi1_5.h`, `dcomp.h`, `audioclient.h`, `dwmapi.h`) y la sonda `--probe 25` antes de editar código de la **Subfase 1.2**.~~ *(Completado: cabeceras verificadas sin errores y línea base guardada en `build/metrics/windows-baseline-v1.0.2-probe25.log`; sonda sostenida `--probe 1800` disponible como validación extendida)*
4. ~~Implementar **Subfase 1.2** en Windows 11 y validar `--probe 25`.~~ *(Completado: migración VMR-9/D3D9 → D3D11 + DXGI 1.3+ Flip Discard Waitable `MaxFrameLatency = 1`, `0` descartes y `2,21 ms` latencia media; ver Sección 3.4)*
5. ~~Certificar **`Hardware Composed: Independent Flip`** (ventana) y **`Hardware: Independent Flip`** (pantalla completa sin bordes / `--allow-tearing`) con **Intel PresentMon** para cerrar la **Subfase 1.2**.~~ *(Completado: 100 % `Hardware Composed: Independent Flip` en fullscreen y windowed-allow-tearing, 99,89 % en windowed, 0 `Copy with GPU GDI`, `MsUntilDisplayed = 2,11 ms` con `--allow-tearing` fullscreen en `build/metrics/presentmon-*.csv`)*
6. ~~**Subfase 1.3 (`macOS ✅ / Windows ✅`):** Control de energía y resiliencia dinámica HDMI en ambas plataformas (cierre completo de la **Fase 1**).~~ *(Completado ✅: ver Secciones 3.5, 3.5.1 y Walkthroughs)*
7. ~~Implementar **Subfase 2.1** en macOS (minimonitor flotante `NSPanel`, proporción bloqueada, atajos idiomáticos, persistencia `UserDefaults`, barra flotante evolucionada y HUD técnico `⌘I`).~~ *(Completado ✅; ver Sección 3.6 y Walkthrough)*
8. ~~Implementar **Subfase 2.2** en Windows 11 (DirectComposition, HiDPI `PerMonitorV2`, barra flotante y minimonitor).~~ *(Completado ✅; ver Sección 3.6.1 y Walkthrough)*
9. ~~Implementar **Subfase 2.3 Windows** (`IAudioClient3` + `IMMNotificationClient` + Real-Time Work Queue) para cerrar la Fase 2.~~ *(Completado ✅; ver Sección 3.7.1 y Walkthrough)*
10. **Siguiente en Windows 11:** **Subfase 3.1 Windows** (3,5 mm vía `IKsPropertySet` + diagnóstico); en **macOS**, Subfase 3.1 completada ✅ (**siguiente tras alinear Windows: Subfase 3.3 puerta de calidad v2.0**). *(Nota: sonda sostenida `--probe 1800` disponible para la puerta de calidad Subfase 3.3.)*

---

## 2. Inventario Real del Código Base (`bfe2e57`)

| Plataforma / Área | Archivos clave | Estado técnico auditado en Fase 0 |
| :--- | :--- | :--- |
| **macOS Visor** | `macos/CaptureProbe.swift`, `macos/ViewerUI.swift`, `macos/VideoView.swift`, `macos/AudioPlayback.swift`, `macos/HD60SStream.{h,cpp}`, `macos/Probe-Info.plist` | **Subfase 1.1 ✅ · Subfase 1.3 macOS ✅ · Subfase 2.1 macOS ✅ · Subfase 2.3 macOS ✅ · Subfase 3.1 macOS ✅:** AppKit `NSWindow` estándar + `MiniMonitorPanel` (`NSPanel` sin bordes `[.borderless, .resizable]` con activación al clic, cursores y redimensionado nativo en bordes/esquinas, niveles `.floating`/`.mainMenu`, `[.canJoinAllSpaces, .fullScreenAuxiliary]`) con *reparenting* directo sobre `CAMetalLayer` en hilo `.userInteractive` (`maximumDrawableCount = 2`, `CVPixelBufferPool` + `CVMetalTextureCache`); bloqueo de aspecto (`Auto / 16:9 / 4:3 / 16:10 / 21:9 / Libre`), arrastre interior determinista (`acceptsFirstMouse = true` + bucle `trackEvents`), atajos (`⌘F`, `⌘T`/`⌘⇧P`, `M`, `⌘↑`/`⌘↓`, `⌘I`, `⌘B`) y persistencia de geometría/pantalla en `UserDefaults`; barra flotante adaptativa (3 s) con silencio, chincheta, HUD técnico a 1 Hz, conmutador de entrada HD60 S (`≥ 420 pt`) y selector real de salida de audio conectado a **Core Audio AUHAL (`kAudioUnitSubType_HALOutput`)** con búfer defensivo (128 muestras), rampa de ganancia de 10 ms, listeners con debounce de 150 ms, persistencia/fallback por UID y detención automática (`AudioOutputUnitStop`) sin señal o tras 10 s sin vídeo; control de energía `IOPMAssertionCreateWithName` (`PreventUserIdleDisplaySleep`, liberación tras 10 s); motor en proceso `HD60SStream` con soporte bifurcado Gen 1 (`MST3367`) / Gen 2 (`IT6802E`), transporte dual Isócrono (`alt 2`) y Bulk asíncrono (`alt 4`, `--usb-bulk` + `UserDefaults`), conmutador en caliente HDMI ↔ 3,5 mm (*Chat Link*) sobre CS42L51 (`I2C 0x94/0x95`) verificado por `Chip_ID` y diagnóstico USB ampliado (VID/PID, generación, velocidad USB 2.0/3.0, transporte y errores) en `ReCapture Probe.app` e `Información y atajos…`. |
| **macOS Captura USB** | `macos/vendor/hd60s-arm64/src/{start.cpp,demux.c,hd60s_ids.h,hd60s_ipc.h,init_regs.h,vendor_regs.h}`, `macos/vendor/hd60s-arm64/data/cold-init-replay.txt`, `macos/build-capture.sh`, `macos/build-probe.sh` | Controlador comunitario `adam8113/hd60s-arm64` (`67a16df`, licencia **MIT**). Enumera VID `0x0FD9` y 4 PIDs con bifurcación Gen 1 (`0x004f`, `0x005e`, `0x0074` — `MST3367`) vs. Gen 2 (`0x0076` — `IT6802E`), diagnóstico de velocidad USB 2.0/3.0, `phaseBulk` (`alt 4`) integrado con `--report-hdmi` y estadísticas `recapture-usb-stats`, y bloqueo estricto en capa de transporte contra opcodes Flash/EEPROM. |
| **Windows 11** | `main.cpp`, `dshow_sink.{h,cpp}`, `d3d11_renderer.{h,cpp}`, `wasapi_audio.{h,cpp}`, `audio_ring_buffer.{h,cpp}`, `viewer_prefs.{h,cpp}`, `overlay_layout.{h,cpp}`, `audio_output_contract.h`, `build.ps1`, `ReCapture.rc`, `ReCapture.manifest`, `resource.h` | **Subfase 1.2 ✅ · Subfase 1.3 ✅ · Subfase 2.2 ✅ · Subfase 2.3 ✅:** Win32 STA (`WS_EX_NOREDIRECTIONBITMAP`) + manifiesto HiDPI `PerMonitorV2` (`WM_DPICHANGED`, `WM_GETDPISCALEDSIZE`, `MulDiv`, `AdjustWindowRectExForDpi`) + estética Windows 11 (`DWMWA_USE_IMMERSIVE_DARK_MODE`, `DWMWCP_ROUND` / `DWMWCP_DONOTROUND`) + filtros sink DirectShow (`D3D11VideoSinkFilter` con buzón atómico 3 ranuras y `PcmAudioSinkFilter` no bloqueante sobre `AudioRingBuffer` con deriva adaptativa y rampa de ganancia de `10 ms`) + hilo D3D11 (`SetMultithreadProtected(TRUE)`) + motor híbrido **DXGI 1.3+ `FLIP_DISCARD` (`MaxFrameLatency = 1`)** (`CreateSwapChainForComposition` ↔ `CreateSwapChainForHwnd` + `--allow-tearing`, `2,19 ms` `MsUntilDisplayed` y `100 %` `Hardware Composed: Independent Flip`) + barra flotante y HUD técnico (`Ctrl+I`, 1 Hz) en GPU (`DirectComposition` + `Direct2D`/`DirectWrite`, retirada total tras `3 s` / `Ctrl+B`) + minimonitor sin bordes *Always-on-Top* (`Ctrl+T`), bloqueo de aspecto, clic transparente (`Ctrl+Shift+T`) y persistencia en Registro + hot-plug USB/KS (`RegisterDeviceNotificationW`) + motor de audio **WASAPI `IAudioClient3`** (`GetSharedModeEnginePeriod` / `InitializeSharedAudioStream` con fallback silencioso y modo exclusivo opcional `AUDCLNT_SHAREMODE_EXCLUSIVE`) alimentado por **Real-Time Work Queue API (`rtworkq.dll` Pro Audio + respaldo MMCSS `avrt`)**, enumeración `IMMDeviceEnumerator` + `IMMNotificationClient` con debounce `150 ms`, fallback y reconexión automática sobre `IAudioOutputController`. Compila sin advertencias con `llvm-mingw-20261117-ucrt-x86_64` (`-std=c++17`). |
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

### 3.5.1 Métricas verificadas tras Subfase 1.3 — Windows 11 (1080p60 SDR, PS5, `--probe 25` + `powercfg /requests`)

| Métrica | Subfase 1.2 (`windows-subfase1.2-probe25.log`) | **Subfase 1.3 Windows** (`build/metrics/windows-subfase1.3-probe25.log`) |
| :--- | :--- | :--- |
| **Duración / FPS peor intervalo ~1 s** | `25,00 s` · `59,0 fps` | **`25,00 s` · `59,0 fps`** |
| **Fotogramas recibidos / presentados / descartes** | `1495` / `1495` / **`0`** | **`1495` / `1495` / `0`** |
| **Latencia recepción → presentación** | `2,21 ms` media · `11,54 ms` máx. | **`1,68 ms` media · `6,70 ms` máx.** |
| **Audio (`Interrupciones` / `Silencio ms`)** | `0` / `0 ms` (`1` discontinuidad, búfer `34 %`) | **`0` / `0 ms`** (`1` discontinuidad inicial, búfer `34 %`, `48000 Hz` 2 ch 16 bits) |
| **Presentación DXGI** | `FlipDiscard, MaxFrameLatency=1, BufferCount=2` | **`FlipDiscard, MaxFrameLatency=1, BufferCount=2, AllowTearing=0 (soportado=1)`** |
| **Energía (`powercfg /requests` + `--probe 25`)** | Sin control | **`SetThreadExecutionState` activo (`1` activación, `0` liberaciones en `--probe 25`)**; `powercfg /requests` verificado en PowerShell Admin con `ReCapture.exe` en `DISPLAY` + `SYSTEM` al reproducir, liberado al instante al minimizar y `Ninguna` tras `> 10 s` en «Sin señal» / USB desconectado |
| **Resiliencia HDMI y hot-plug USB** | Resolución fija al conectar | **Cambio en vivo PS5 `1080p ↔ 720p`** sin reiniciar visor ni perder ventana/audio; **desconexión USB física** limpia al instante el fotograma hacia «Capturadora no encontrada» y reconecta automáticamente; harness sintético GPU/COM (`3/3 PASS`, `reallocs=3, swapChains=1`, verificación `PrintWindow`) |

### 3.6 Métricas verificadas tras Subfase 2.1 — macOS (Mac mini M4, 1080p60 SDR, PS5, minimonitor `NSPanel` + HUD técnico 1 Hz)

| Métrica | Subfase 1.3 macOS | **Subfase 2.1 macOS** (`build/metrics/macos-subfase2.1-minimoni-*.txt`) |
| :--- | :--- | :--- |
| **FPS presentados / Descartes buzón** | `59,92 fps` · `4` descartes (`0,056 %`) | **`59,94 fps`** (`59,7 – 60,3 fps`) · **`0` descartes en 2 700 frames (`0,000 %`)** |
| **Latencia recepción → presentación** | `19,19 ms` media · `63,8 ms` pico | **`12,97 ms` media** (`10,5 – 16,4 ms`) · **`57,5 ms` pico** |
| **Audio** | `0` vaciados / `0` desbordamientos (`48 kHz`) | **`0` vaciados / `0` desbordamientos** (`1 912 832` muestras/ch a `48 000 Hz`) |
| **CPU conjunta (media / pico)** | `10,28 %` / `11,0 %` | **`9,95 %` / `11,4 %`** (con `NSPanel` flotante + HUD técnico 1 Hz activo) |
| **RAM RSS** | `123,7 → 120,7 MiB` | **`127,1 → 120,3 MiB`** (estable) |
| **Aserciones `pmset` y `UserDefaults`** | `PreventUserIdleDisplaySleep` (`id=34017`) | Verificado en `build/metrics/macos-subfase2.1-pmset.txt`: `PreventUserIdleDisplaySleep = 1` en ventana estándar (`id=37224`) y en `NSPanel` flotante (`id=37295`); `0` al salir; pausa/liberación a los 10 s ante oclusión comprobada; geometría/pantalla persistida en `UserDefaults` |

### 3.6.1 Métricas verificadas tras Subfase 2.2 — Windows 11 (1080p60 SDR, PS5, DirectComposition + `PerMonitorV2` + minimonitor)

| Métrica | Subfase 1.3 Windows | **Subfase 2.2 Windows** (`build/metrics/windows-subfase2.2-probe25.log`) |
| :--- | :--- | :--- |
| **Duración / Peor intervalo ~1 s** | `25,00 s` · `59,0 fps` | **`25,02 s` · `59,0 fps`** |
| **Fotogramas recibidos / presentados / descartes** | `1495` / `1495` / `0` | **`1495` / `1495` / `0`** |
| **Latencia recepción → presentación** | `1,68 ms` media · `6,70 ms` máx. | **`1,81 ms` media · `7,23 ms` máx.** |
| **Audio (`Interrupciones` / `Silencio ms`)** | `0` / `0 ms` (`34 %` búfer) | **`0` / `0 ms`** (`1` discontinuidad inicial, búfer `33 %`, `48000 Hz` 2 ch 16 bits) |
| **Presentación DXGI** | `FlipDiscard, MaxFrameLatency=1, BufferCount=2` | **`FlipDiscard (DirectComposition), MaxFrameLatency=1, BufferCount=2, AllowTearing=0 (soportado=1)`** |
| **Certificación Intel PresentMon (`presentmon-subfase2.2-*.csv`)** | N/A | **Ventana (`897/897`)**: `100 %` `Hardware Composed: Independent Flip` (`0` `Dropped`, `MsInPresentAPI=0,23 ms`, `MsUntilDisplayed=10,64 ms`) · **Minimonitor (`896/896`)**: `100 %` `Hardware Composed: Independent Flip` (`0` `Dropped`, `MsUntilDisplayed=11,53 ms`) · **Fullscreen + `--allow-tearing` (`897/897`)**: `100 %` `Hardware Composed: Independent Flip` (`AllowsTearing=1`, `SyncInterval=0`, `0` `Dropped`, `MsInPresentAPI=0,07 ms`, **`MsUntilDisplayed = 2,19 ms`** máx. `6,80 ms`) |
| **Pruebas unitarias + escritorio** | `3/3 PASS` | **`5/5 PASS`** (curva logarítmica, `WM_SIZING` 8 bordes × `96/144/192` DPI, layout `< 420` DIP, Registro, `WS_EX_NOREDIRECTIONBITMAP` + DComp) y **verificación en vivo OK** (barra 3 s / `Ctrl+B`, minimonitor `Ctrl+T`, arrastre, aspecto, HUD `Ctrl+I`, clic transparente `Ctrl+Shift+T` + bandeja, esquinas redondeadas, persistencia y hot-plug USB) |

### 3.7 Métricas verificadas tras Subfase 2.3 — macOS (Mac mini M4, 1080p60 SDR, PS5, Core Audio AUHAL, 2 min · 12 muestras × 10 s)

| Métrica | Subfase 2.1 macOS | **Subfase 2.3 macOS** (`build/metrics/macos-subfase2.3-*.txt`) |
| :--- | :--- | :--- |
| **Motor de audio y búfer HAL** | `AVAudioEngine` (Sistema) | **Core Audio AUHAL (`kAudioUnitSubType_HALOutput`)**, `Float32` canónico no entrelazado, objetivo `128` muestras (`128` en `LG HDR 4K`, `256` en `AirPods de Guillermo`) |
| **Audio (`vaciados` / `desbordamientos`)** | `0` / `0` (`1 912 832` muestras/ch) | **`0` vaciados / `0` desbordamientos** (`5 762 560` muestras/ch a `48 000 Hz → 48 000 Hz` en 12 intervalos de 10 s) |
| **CPU conjunta (media / pico)** | `9,95 %` / `11,4 %` | **`9,59 %` media (`8,0 – 10,4 %`) / `10,4 %` pico** |
| **RAM RSS** | `127,1 → 120,3 MiB` | **`127,0 → 120,8 MiB`** (estable) |
| **Aserciones `pmset` y liberación `coreaudiod`** | `PreventUserIdleDisplaySleep = 1` (`coreaudiod` retenía en espera) | `PreventUserIdleDisplaySleep = 1` (`id=42183`) + `coreaudiod` activo durante reproducción (`PID 60070`); **`0` aserciones de `ReCapture` y `0` aserciones de `coreaudiod` para su PID** en espera (`Sin señal HDMI`), tras timeout de vídeo (10 s en harness `verify_auhal`) y al salir (`build/metrics/macos-subfase2.3-pmset.txt`) |

### 3.7.1 Métricas verificadas tras Subfase 2.3 — Windows 11 (1080p60 SDR, HD60 S, WASAPI `IAudioClient3` + RTWQ, `--probe 25`)

| Métrica (`--probe 25`) | Subfase 2.2 (DirectSound) | **Subfase 2.3 Windows** (`build/metrics/windows-subfase2.3-probe25.log`) |
| :--- | :--- | :--- |
| **Motor de audio y planificador** | `CLSID_DSoundRender` (Sistema) | **WASAPI `IAudioClient3`** (`Altavoces (Realtek(R) Audio)`, periodo `480` muestras / `10,00 ms`, búfer `1056` muestras, `48000 Hz` 2 ch `32 bits`, cola **`Real-Time Work Queue`**) |
| **Audio (`Interrupciones` / `Silencio ms`)** | `0` / `0 ms` (`33 %` búfer) | **`0` / `0 ms`** (`1` discontinuidad inicial, bloque `10 ms`, ajuste reloj `1` @ `48180 Hz`, búfer `19 %`) |
| **Duración / Peor intervalo ~1 s** | `25,02 s` · `59,0 fps` | **`25,00 s` · `59,0 fps`** |
| **Fotogramas recibidos / presentados / descartes** | `1495` / `1495` / `0` | **`1494` / `1494` / `0`** |
| **Latencia recepción → presentación** | `1,81 ms` media · `7,23 ms` máx. | **`1,53 ms` media · `7,74 ms` máx.** *(sin regresión)* |
| **Pruebas unitarias e integración WASAPI** | `5/5 PASS` | **`7/7 PASS`** (curva logarítmica, `AudioRingBuffer` formatos + rampa `10 ms`, deriva `±200 ppm` + remuestreo `48 → 44,1/96 kHz`, empaquetado `Int24In32`/`Int32`/mono/6 ch, `PcmAudioSinkFilter` COM, `WasapiAudioEngine` en vivo con fallback/preservación de ID y persistencia en Registro) |

### 3.8 Métricas verificadas tras Subfase 3.1 — macOS (Mac mini M4, HD60 S `0x0FD9:0x005E` Gen 1 MST3367, PS5 1080p60 SDR, 6 muestras × 10 s por modo)

| Métrica | Subfase 2.3 macOS | **Subfase 3.1 Isócrono (HDMI)** (`build/metrics/macos-subfase3.1-isoc-*.txt`) | **Subfase 3.1 `--usb-bulk` (3,5 mm)** (`build/metrics/macos-subfase3.1-bulk-*.txt`) |
| :--- | :--- | :--- | :--- |
| **Identidad y enlace USB (`start probe`)** | No reportado en UI | **`0x0FD9:0x005E` (`Gen 1 MST3367`) · `SuperSpeed (USB 3.0)`** (`373` transferencias `alt 2`, `0` errores, `258,2 MB/s`) | **`0x0FD9:0x005E` (`Gen 1 MST3367`) · `SuperSpeed (USB 3.0)`** (`2949` transferencias `alt 4`, `0` errores, `257,7 MB/s`) |
| **Audio AUHAL (`vaciados` / `desbordamientos`)** | `0` / `0` (`5 762 560` muestras/ch en 120 s) | **`0` vaciados / `0` desbordamientos** (`2 880 000` muestras/ch a `48 kHz` en 60 s) | **`0` vaciados / `0` desbordamientos** (`2 879 232` muestras/ch a `48 kHz` en 60 s) |
| **Auditoría CS42L51 (`OSLog`)** | N/A | **`Chip_ID=0xD9` · `verificado=true`** (`[04=0x0E 07=0x00 0E=0x80 0F=0x80 10=0x05 11=0x05]`) | **`Chip_ID=0xD9` · `verificado=true`** (`[04=0x0E 07=0x00 0E=0x00 0F=0x00 10=0x85 11=0x85]`) |
| **CPU conjunta (media / pico)** | `9,59 %` / `10,4 %` | **`8,92 %` media (`7,7 – 10,1 %`) / `10,1 %` pico** | **`15,53 %` media (`10,8 – 17,1 %`) / `17,1 %` pico** |
| **RAM RSS (inicio → fin)** | `127,0 → 120,8 MiB` | **`125,4 → 116,8 MiB`** (estable) | **`115,8 → 112,3 MiB`** (estable) |
| **Lista blanca Flash/EEPROM y pruebas sintéticas** | N/A | `PASS cold-init allowlist: checked=9957 skippedStd=43 blocked=0` · `PASS runtime Flash/EEPROM & Gen 2 guard` · `PASS demux & diagnostics: frames=22 formatChanges=2 audioBytes=48000` | Misma batería sintética + `ReCapture Probe.app` OK en Isócrono y `--usb-bulk` (`build/metrics/macos-subfase3.1-probe-oslog.txt`) |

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
| `2026-12-05` | **macOS: Minimonitor nativo por *reparenting* a `NSPanel` sobre `CAMetalLayer` (Subfase 2.1)** | Se descarta `AVPictureInPictureController` para preservar el pipeline Metal y evitar restricciones de captura/shaders. `ProbeWindow` traslada `rootContentView` entre `NSWindow` estándar y `MiniMonitorPanel` (`[.borderless, .resizable]`, `becomesKeyOnlyIfNeeded = false`, `canBecomeMain = true`, `.floating`/`.mainMenu`, `[.canJoinAllSpaces, .fullScreenAuxiliary]`) con `applicationShouldTerminateAfterLastWindowClosed = false` (en `VIEWER`, delegando el cierre explícito a `windowWillClose` / `⌘W` / `⌘Q`), `acceptsFirstMouse = true`, arrastre interior determinista vía `trackEvents`, cursores `NSCursor.frameResize` y redimensionado por bordes/esquinas en `MiniMonitorPanel`, `metalLayer.isOpaque = true`, `contentsScale` sincronizado y esquinas redondeadas únicamente en la vista contenedora; la barra flotante oculta el selector de audio bajo `380 pt` de ancho y queda desacoplada para conectar AUHAL en la Subfase 2.3. |
| `2026-12-05` | **macOS: Core Audio AUHAL (`kAudioUnitSubType_HALOutput`), rampa de 10 ms y liberación `coreaudiod` (Subfase 2.3)** | Sustituye `AVAudioEngine` por `kAudioUnitSubType_HALOutput` en `AudioPlayback.swift` con búfer defensivo de `128` muestras (clampeado al rango HAL sin elevar tamaños menores ya fijados), rampa lineal de ganancia de `10 ms` en `AudioBuffer`, selector en `FloatingControlsBar` + menú `Audio → Salida de audio` con persistencia `AudioOutputDeviceUID` y fallback limpio al predeterminado sin borrar el UID fijado, listeners Core Audio con debounce de `150 ms` sobre cola serie (sin interrumpir una salida fijada cuando cambia la predeterminada del sistema) y detención automática (`AudioOutputUnitStop` tras espera adaptativa `25–60 ms`) cuando no hay señal o tras 10 s sin fotogramas de vídeo, resolviendo la retención de `PreventUserIdleSystemSleep` en `coreaudiod` observada en Subfase 1.3. |
| `2026-12-05` | **macOS: Endurecimiento HD60 S — Gen 1/2, Bulk asíncrono `alt 4`, CS42L51 3,5 mm y guardia Flash/EEPROM (Subfase 3.1)** | Bifurca limpiamente Gen 1 (`0x004F/0x005E/0x0074`, `MST3367`) frente a Gen 2 (`0x0076`, `IT6802E`) omitiendo `cold-init-replay.txt` y `0x509c` en Gen 2 (solo despertar mínimo FX3 `0xC2/0xC7/0xC1` si `gpio 0x39 <= 0`); impone lista blanca anti-Flash/EEPROM (`0xA0` y `0x50A0..0x50AF` bloqueados) en `ctl()` y `ctlTransfer()`; añade transporte Bulk asíncrono (`alt 4`, 8 × `256 KiB` `ReadPipeAsync`, sin inflar `errorCount` en timeouts vacíos) activable por `--usb-bulk` y `UserDefaults` (`HD60SUSBBulkEnabled`) con drenaje determinista al conmutar en vivo; implementa conmutación en caliente HDMI ↔ 3,5 mm (*Chat Link*) sobre el códec `CS42L51` (`I2C 0x94/0x95` vía `0x5066`) verificando `Chip_ID` (`0x01` = `0xD8..0xDF`) y auditando `0x04/0x07/0x0E..0x11` en `OSLog` (`0x00` = `0 dB` en analógico, `0x85` mute en digital). |
| `2026-12-06` | **Windows 11: Control de energía `SetThreadExecutionState` en hilo UI y resiliencia HDMI DirectShow/D3D11 (Subfase 1.3)** | `PowerStateController` ligado al hilo UI (`ownerThreadId` + RAII) activa `ES_CONTINUOUS \| ES_DISPLAY_REQUIRED \| ES_SYSTEM_REQUIRED` por flanco tras presentar un fotograma válido en ventana visible, libera de inmediato al minimizar/ocultar/cerrar y tras `10 s` en espera/sin señal/*stall*. `D3D11VideoSinkPin` implementa `IPinConnection` y reconexión dinámica protegiendo el estado con `pinLock_` sin retenerlo en llamadas COM, separa *stride* de superficie frente a `rcSource` en `ParseYuy2Format` y drena la GPU (`D3D11_QUERY_EVENT` + `Flush`) en `D3D11Renderer::UploadYuy2Frame` reasignando solo `sourceTexture_` mientras preserva el SwapChain `FLIP_DISCARD`, ventana y audio. |
| `2026-12-06` | **Windows 11: Pantallas de estado sobre el SwapChain `FLIP_DISCARD` y detección activa de desconexión USB (Subfase 1.3)** | Reemplaza la destrucción del SwapChain y el respaldo GDI `WM_PAINT` (decisión del `2026-12-04`) porque DWM de Windows 11 retiene el último fotograma Flip congelado tras liberar `IDXGISwapChain1` (comprobado vía `PrintWindow`). `D3D11Renderer::DrawStatusAndPresent()` dibuja el estado mediante `DIBSection` BGRA → `UpdateSubresource` → `Present(1, 0)` una sola vez por cambio/redimensionado (`0 %` CPU/GPU en reposo, sin contar en `presentedFrames_`), combinado con `WM_DEVICECHANGE` (`IsSourcePresent`) y detección de *stall* (`2 s`) en `ReadSignal`. |
| `2026-12-06` | **Windows 11: Composición híbrida DirectComposition + Direct2D/DirectWrite y preservación de `--allow-tearing` (Subfase 2.2)** | Usa `CreateSwapChainForComposition` (`BufferCount = 2`, `FLIP_DISCARD`, `MaxFrameLatency = 1`) en ventana, minimonitor y fullscreen VSync, manteniendo `CreateSwapChainForHwnd` (`BufferCount = 3`, `ALLOW_TEARING`) en fullscreen VRR (desvinculando `dcompTarget_` al ocultarse barra/HUD tras `3 s` o `Ctrl+B` y drenando con `ClearState` + `Flush` al conmutar para cumplir la regla DXGI de un único SwapChain por `HWND`). Barra y HUD (`Ctrl+I`, 1 Hz) dibujan con Direct2D/DirectWrite sobre `IDCompositionSurface` del tamaño exacto de cada píldora compensando el `POINT offset` del atlas DWM en `BeginDraw`, y `DrawStatusAndPresent()` pasa a texto DirectWrite HiDPI. |
| `2026-12-06` | **Windows 11: `WS_EX_NOREDIRECTIONBITMAP` para clic transparente, `0`-inset en minimonitor y hot-plug USB/KS (Subfase 2.2)** | Crea la ventana principal con `WS_EX_NOREDIRECTIONBITMAP` para evitar que el *redirection bitmap* opaco de GDI genere un velo gris al atenuar `rootVisual_` mediante `IDCompositionEffectGroup::SetOpacity`, conservando `WS_EX_LAYERED \| WS_EX_TRANSPARENT` para el paso de entrada con escape garantizado (`RegisterHotKey(Ctrl+Shift+T)` + icono temporal en bandeja `Shell_NotifyIconW`, nunca persistido activo al inicio). `ComputeNonClientInsets` fuerza márgenes `0×0` en minimonitor sin bordes (`WM_NCCALCSIZE = 0`) evitando deriva en `WM_SIZING` y `WM_GETDPISCALEDSIZE`; `IAudioOutputController` sobre `IBasicAudio` desacopla la UI para acoplar WASAPI en Subfase 2.3; y `RegisterDeviceNotificationW` (`GUID_DEVINTERFACE_USB_DEVICE` + `KSCATEGORY_CAPTURE`) habilita hot-plug inmediato. |
| `2026-12-06` | **Windows 11: `PcmAudioSinkFilter` + `AudioRingBuffer` + `WasapiAudioEngine` (`IAudioClient3`, `IMMNotificationClient`, `rtworkq.dll` + respaldo `avrt`) (Subfase 2.3)** | Sustituye `CLSID_DSoundRender` por un sumidero DirectShow propio no bloqueante (`PcmAudioSinkFilter`) y un *ring buffer* estéreo `float32` preasignado (`9600` muestras, pre-llenado `40 ms`, deriva adaptativa `±0,6 %`, rampa lineal `10 ms`). `WasapiAudioEngine` corre en hilo MTA dedicado, enumera `eRender` activos con `IMMNotificationClient` (5 métodos puros + debounce `150 ms`, fallback y reconexión sin borrar `AudioOutputDeviceId`), negocia `IAudioClient3` en periodo mínimo (con fallback silencioso a periodo compartido por defecto ante `AUDCLNT_E_INVALID_DEVICE_PERIOD`/`AUDCLNT_E_UNSUPPORTED_FORMAT`) y ofrece modo exclusivo opcional (`AUDCLNT_SHAREMODE_EXCLUSIVE`, manejando `AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED`, `wValidBitsPerSample` para `Int24In32` y escritura completa `bufferFrameCount` sin `GetCurrentPadding`). Al omitir `llvm-mingw` x86_64 `librtworkq.a` pese a incluir `rtworkq.h`, se carga `rtworkq.dll` dinámicamente (`RtwqLockSharedWorkQueue("Pro Audio")`) con drenaje seguro bajo `StreamPumpState::lock` antes de `Stop`/`RtwqShutdown` y respaldo automático MMCSS (`-lavrt`). |

---

## 5. Registro de Auditorías y Walkthroughs

- **Fase 0 — Auditoría Forense:** Artifact `auditoria_fase0.md` (estado `bfe2e57` / `baseline-v1.0.2`).
- **Subfase 1.1 — Optimización Metal / Zero-Copy macOS:** Artifact [`walkthrough.md`](file:///Users/ggallo/.gemini/antigravity/brain/bc379904-a8c3-45fe-8da6-474c552d1449/walkthrough.md) · Métricas en `build/metrics/macos-subfase1.1-{oslog,resources}.txt`.
- **Subfase 1.2 — Migración D3D11 + DXGI 1.3+ Flip Discard (Windows 11):** Artifact [`walkthrough.md`](file:///C:/Users/GGA09/.gemini/antigravity/brain/8cf8d803-dcd4-401c-8c26-3b7f967bce0d/walkthrough.md) · Métricas en `build/metrics/windows-subfase1.2-probe25.log` y `build/metrics/presentmon-*.csv`.
- **Subfase 1.3 — Control de energía y resiliencia HDMI (`macOS ✅ / Windows ✅` — Fase 1 cerrada):** Artifact macOS [`walkthrough.md`](file:///Users/ggallo/.gemini/antigravity/brain/999e696b-9efc-443f-aa8e-8b5418d16139/walkthrough.md) (`build/metrics/macos-subfase1.3-{oslog,resources}.txt`) · Artifact Windows [`walkthrough.md`](file:///C:/Users/GGA09/.gemini/antigravity/brain/56c96f9b-370d-4a87-9d8f-5949eb132762/walkthrough.md) (`build/metrics/windows-subfase1.3-probe25.log`)
- **Subfase 2.1 — Minimonitor nativo `NSPanel`, proporción bloqueada, atajos y HUD (macOS ✅):** Artifact [`walkthrough.md`](file:///Users/ggallo/.gemini/antigravity/brain/0a86209c-3ee1-4e8a-a5fb-115b1777b39f/walkthrough.md) · Métricas en `build/metrics/macos-subfase2.1-minimoni-{oslog,resources}.txt` y `build/metrics/macos-subfase2.1-pmset.txt`.
- **Subfase 2.2 — Paridad total Windows 11: DirectComposition, HiDPI `PerMonitorV2`, minimonitor, clic transparente y hot-plug USB (`Windows ✅`):** Artifact [`walkthrough.md`](file:///C:/Users/GGA09/.gemini/antigravity/brain/cd9e4944-57b0-48f9-a5af-3344d528fd55/walkthrough.md) · Métricas en `build/metrics/windows-subfase2.2-probe25.log` y `build/metrics/presentmon-subfase2.2-{windowed,minimonitor,fullscreen-tearing}.csv`.
- **Subfase 2.3 — Motor Core Audio AUHAL / WASAPI `IAudioClient3`, selector de salida y hot-plug (`macOS ✅ / Windows ✅` — Fase 2 cerrada):** Artifact macOS [`walkthrough.md`](file:///Users/ggallo/.gemini/antigravity/brain/a5a78405-3e97-4471-8349-6f8f082dff72/walkthrough.md) (`build/metrics/macos-subfase2.3-{oslog,resources,pmset}.txt`) · Artifact Windows [`walkthrough.md`](file:///C:/Users/GGA09/.gemini/antigravity/brain/64c79dbe-c137-4e1b-8750-35195c5844e6/walkthrough.md) (`build/metrics/windows-subfase2.3-probe25.log`).
- **Subfase 3.1 — Endurecimiento HD60 S: Gen 1/2, modo Bulk, entrada 3,5 mm y diagnóstico USB (`macOS ✅ / Windows pendiente`):** Artifact [`walkthrough.md`](file:///Users/ggallo/.gemini/antigravity/brain/367e17f2-5a56-4f41-847c-8ee780eada46/walkthrough.md) · Métricas en `build/metrics/macos-subfase3.1-{probe-oslog,isoc-oslog,isoc-resources,bulk-oslog,bulk-resources}.txt`.
