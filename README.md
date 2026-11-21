# ReCapture

Visor de la PS5 para Windows 11 x64 y la Elgato Game Capture HD60 S. Muestra vídeo de hasta 1080p60 y reproduce el audio por la salida predeterminada de Windows. El controlador de Elgato debe estar instalado.

## Abrir y usar

1. Conecta la PS5 al HDMI de entrada de la HD60 S y conecta la capturadora por USB 3.0 al PC.
2. Cierra 4K Capture Utility si está abierta.
3. Abre `build\ReCapture.exe`. La aplicación detecta la HD60 S automáticamente.

Puedes mover y redimensionar la ventana. Haz doble clic en la imagen o pulsa **Ctrl+F** para alternar la pantalla completa. **Esc** restaura la ventana. Ajusta el volumen de ReCapture desde el mezclador de Windows.

| Mensaje | Qué significa |
| --- | --- |
| Sin señal | La HD60 S está conectada y su entrada HDMI no tiene señal. |
| Capturadora no encontrada | Windows aún no expone la fuente de vídeo de la HD60 S. |
| Capturadora ocupada | Windows ha indicado que otro proceso está usando la fuente. |
| No se puede iniciar la captura | Windows o el controlador devolvió otro error al abrir la captura. |

Cuando vuelve la señal o reconectas la capturadora, ReCapture reintenta la reproducción automáticamente.

## Compilar

Desde la carpeta del proyecto, ejecuta `.\build.ps1` en PowerShell. El script genera `build\ReCapture.exe` y usa la instalación local de LLVM-MinGW x64. En otro equipo puedes pasar la ruta a `clang++.exe` con `-Compiler`. [LLVM-MinGW 20261117](https://github.com/mstorsjo/llvm-mingw/releases/tag/20261117)

## Diagnóstico

Cierra ReCapture antes de iniciar otra instancia. Puedes medir la reproducción durante 25 segundos y guardar los contadores del renderizador desde PowerShell.

```powershell
$probeLog = Join-Path $env:TEMP 'ReCapture-probe.log'
Start-Process -FilePath .\build\ReCapture.exe -ArgumentList '--probe', '25' -Wait -RedirectStandardOutput $probeLog
Get-Content -LiteralPath $probeLog
```

`--monitor` toma las mismas medidas y deja el visor abierto al terminar. El [plan de acción](PLAN.md) recoge las pruebas realizadas y sus resultados.
