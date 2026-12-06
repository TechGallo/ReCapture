<p align="center">
  <img src="icons/ReCapture.jpg" alt="ReCapture" width="220">
</p>

# ReCapture

ReCapture recupera la Elgato Game Capture HD60 S como visor HDMI de baja latencia para Windows y macOS. Conecta una consola, una cámara u otra fuente HDMI compatible con la capturadora para ver su señal hasta 1080p60 con mínimo consumo, selector de salida de audio, conmutación de entrada HDMI / 3,5 mm (*Chat Link*), minimonitor flotante e integración nativa en cada sistema.

La captura requiere USB 3 SuperSpeed y una señal HDMI compatible con la HD60 S sin HDCP. Las pruebas del proyecto se han realizado con una PS5 a 1080p60 SDR. La grabación y la retransmisión quedan fuera del alcance actual.

## macOS · Apple Silicon

1. Conecta la fuente al HDMI de entrada de la HD60 S y la capturadora a un puerto USB 3 del Mac.
2. Descarga `ReCapture-v2.0.0-macOS-arm64.zip` en [Releases](https://github.com/TechGallo/ReCapture/releases), descomprímelo y abre `ReCapture.app`.
3. Mueve el ratón sobre el visor para mostrar la barra flotante (volumen, silencio, selector de salida de audio Core Audio AUHAL, conmutador HDMI / 3,5 mm en ancho `≥ 420 pt`, minimonitor, HUD técnico e «Información y atajos…»). La barra y el cursor se ocultan tras tres segundos.

Atajos en macOS: **⌘F** o **doble clic** alternan la pantalla completa, **Esc** vuelve a la ventana, **⌘T** o **⌘⇧P** alternan el minimonitor flotante, **M** silencia o reactiva el audio, **⌘↑** / **⌘↓** ajustan el volumen, **⌘I** muestra u oculta el HUD técnico, **⌘B** alterna la barra flotante y **⌘Q** sale de la aplicación.

La aplicación usa un motor en proceso Metal (`IOSurface` / `CVMetalTextureCache`) y Core Audio AUHAL con soporte Gen 1 (`MST3367`) y Gen 2 (`IT6802E`), transporte USB Isócrono o Bulk (`--usb-bulk`) y conmutación de audio CS42L51 (HDMI ↔ 3,5 mm). Mientras presenta vídeo en ventana visible, mantiene la pantalla activa mediante `IOKit` y libera el audio y el reposo al quedarse sin señal o tras 10 s oculta. El paquete se firma localmente con firma ad hoc. La versión se ha probado en un Mac mini M4 con macOS 27.2.

Para compilar con Xcode, ejecuta `./macos/build-probe.sh --viewer`. El paquete queda en `build/macos/ReCapture.app`. Ejecuta `./macos/build-probe.sh` para generar la aplicación de diagnóstico USB (`ReCapture Probe.app`).

## Windows 11 · x64 (y vista previa ARM64)

1. En **x64**, instala el controlador de Elgato y conecta la HD60 S por USB 3 (en **ARM64 vista previa**, usa `ReCapture-arm64.exe` con el backend WinUSB nativo vinculando la HD60 S mediante Zadig siguiendo la guía integrada en la app).
2. Conecta la fuente al HDMI de entrada y cierra 4K Capture Utility si está abierta.
3. Abre `ReCapture.exe` (o `ReCapture-arm64.exe`). La aplicación detecta la HD60 S automáticamente.

El visor renderiza con **D3D11 + DXGI `FLIP_DISCARD` (`DirectComposition`)**, soporte HiDPI `PerMonitorV2` y audio **WASAPI `IAudioClient3` + Real-Time Work Queue**. Mueve el ratón para abrir la barra flotante (volumen, silencio, salida de audio WASAPI, entrada HDMI / 3,5 mm, minimonitor, HUD e «Información y atajos…») o usa el clic derecho para acceder al menú completo (relación de aspecto, modo exclusivo WASAPI, VRR y opciones).

Atajos en Windows: **Ctrl+F**, **F11** o **doble clic** alternan la pantalla completa sin bordes (**Esc** restaura la ventana), **Ctrl+T** alterna el minimonitor flotante (*Always-on-Top*), **Ctrl+Shift+T** activa o desactiva el clic transparente, **M** / **Ctrl+↑** / **Ctrl+↓** silencian y ajustan el volumen, **Ctrl+I** alterna el HUD técnico, **Ctrl+B** oculta o muestra la barra flotante y el cursor, y **Ctrl+Shift+V** (o `--allow-tearing`) alterna `ALLOW_TEARING` (VRR en pantalla completa sin bordes).

| Mensaje | Qué significa |
| --- | --- |
| Sin señal | La HD60 S está conectada y su entrada HDMI no tiene señal. |
| Capturadora no encontrada | Windows aún no expone la fuente de vídeo de la HD60 S. |
| Capturadora ocupada | Windows ha indicado que otro proceso está usando la fuente. |
| No se puede iniciar la captura | Windows o el controlador devolvió otro error al abrir la captura. |

Cuando vuelve la señal o reconectas la capturadora, ReCapture reintenta la reproducción automáticamente.

### Compilar en Windows

Desde la carpeta del proyecto, ejecuta `.\build.ps1` en PowerShell para generar `build\ReCapture.exe` (x64) o `.\build.ps1 -Arch arm64` para generar `build\ReCapture-arm64.exe` (ARM64) usando la instalación local de LLVM-MinGW. En otro equipo puedes pasar la ruta a `clang++.exe` con `-Compiler`. [LLVM-MinGW 20261117](https://github.com/mstorsjo/llvm-mingw/releases/tag/20261117)

### Diagnóstico en Windows

Cierra ReCapture antes de iniciar otra instancia. Puedes medir la reproducción durante 25 segundos y guardar los contadores del renderizador desde PowerShell.

```powershell
$probeLog = Join-Path $env:TEMP 'ReCapture-probe.log'
Start-Process -FilePath .\build\ReCapture.exe -ArgumentList '--probe', '25' -Wait -RedirectStandardOutput $probeLog
Get-Content -LiteralPath $probeLog
```

`--monitor` toma las mismas medidas y deja el visor abierto al terminar; `--allow-tearing` habilita presentación sin espera de VSync en pantalla completa sin bordes si el monitor/GPU lo soporta; `--usb-winusb` activa el backend WinUSB nativo opcional en x64 y `--usb-bulk` usa transporte Bulk (`alt 4`) con WinUSB. El [plan de acción](PLAN.md) y el [estado de actualización](ESTADO_ACTUALIZACION.md) recogen las pruebas realizadas y sus resultados.
