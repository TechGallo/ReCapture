<p align="center">
  <img src="icons/ReCapture.jpg" alt="ReCapture" width="220">
</p>

# ReCapture

ReCapture recupera la Elgato Game Capture HD60 S como visor HDMI de baja latencia para Windows y macOS. Conecta una consola, una cámara u otra fuente HDMI compatible con la capturadora para ver su señal y escuchar su audio por la salida predeterminada. El objetivo es mostrar hasta 1080p60 con poco consumo y una integración nativa en cada sistema.

La captura requiere USB 3 SuperSpeed y una señal HDMI compatible con la HD60 S sin HDCP. Las pruebas del proyecto se han realizado con una PS5 a 1080p60 SDR. La grabación y la retransmisión quedan fuera del alcance actual.

## macOS · Apple Silicon

1. Conecta la fuente al HDMI de entrada de la HD60 S y la capturadora a un puerto USB 3 del Mac.
2. Descarga el ZIP de macOS en [Releases](https://github.com/TechGallo/ReCapture/releases), descomprímelo y abre `ReCapture.app`.
3. Mueve el ratón sobre el visor para mostrar el volumen y el botón de información. La barra y el cursor se ocultan tras tres segundos. **⌘B** alterna la barra, **doble clic** o **Ctrl+F** alternan la pantalla completa y **Esc** vuelve a la ventana.

La aplicación usa Metal y Core Audio con un controlador comunitario para la HD60 S. Mientras presenta vídeo, mantiene el Mac y la pantalla activos frente al reposo por inactividad. El paquete se firma localmente con firma ad hoc. La versión se ha probado en un Mac mini M4 con macOS 27.2.

Para compilar con Xcode, ejecuta `./macos/build-probe.sh --viewer`. El paquete queda en `build/macos/ReCapture.app`. Ejecuta `./macos/build-probe.sh` para generar la aplicación de diagnóstico USB.

## Windows 11 · x64

1. Instala el controlador de Elgato y conecta la HD60 S por USB 3.
2. Conecta la fuente al HDMI de entrada y cierra 4K Capture Utility si está abierta.
3. Abre `ReCapture.exe`. La aplicación detecta la HD60 S automáticamente.

Puedes mover y redimensionar la ventana. Haz doble clic en la imagen o pulsa **Ctrl+F** para alternar la pantalla completa (y **Ctrl+Shift+V** o `--allow-tearing` para activar VRR en pantalla completa sin bordes). **Esc** restaura la ventana. Ajusta el volumen de ReCapture desde el mezclador de Windows.

| Mensaje | Qué significa |
| --- | --- |
| Sin señal | La HD60 S está conectada y su entrada HDMI no tiene señal. |
| Capturadora no encontrada | Windows aún no expone la fuente de vídeo de la HD60 S. |
| Capturadora ocupada | Windows ha indicado que otro proceso está usando la fuente. |
| No se puede iniciar la captura | Windows o el controlador devolvió otro error al abrir la captura. |

Cuando vuelve la señal o reconectas la capturadora, ReCapture reintenta la reproducción automáticamente.

### Compilar en Windows

Desde la carpeta del proyecto, ejecuta `.\build.ps1` en PowerShell. El script genera `build\ReCapture.exe` y usa la instalación local de LLVM-MinGW x64. En otro equipo puedes pasar la ruta a `clang++.exe` con `-Compiler`. [LLVM-MinGW 20261117](https://github.com/mstorsjo/llvm-mingw/releases/tag/20261117)

### Diagnóstico en Windows

Cierra ReCapture antes de iniciar otra instancia. Puedes medir la reproducción durante 25 segundos y guardar los contadores del renderizador desde PowerShell.

```powershell
$probeLog = Join-Path $env:TEMP 'ReCapture-probe.log'
Start-Process -FilePath .\build\ReCapture.exe -ArgumentList '--probe', '25' -Wait -RedirectStandardOutput $probeLog
Get-Content -LiteralPath $probeLog
```

`--monitor` toma las mismas medidas y deja el visor abierto al terminar; `--allow-tearing` habilita presentación sin espera de VSync en pantalla completa sin bordes si el monitor/GPU lo soporta. El [plan de acción](PLAN.md) recoge las pruebas realizadas y sus resultados.
