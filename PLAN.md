# Plan de acción de ReCapture

## Objetivo y alcance

Abrir ReCapture y jugar a la PS5 desde la imagen de la Elgato HD60 S en el PC. El equipo objetivo es el portátil con Windows 11 Home 25H2 x64, Intel Core i5-1335U, Iris Xe y 16 GB de RAM. El orden de prioridades es **menor retardo de imagen, estabilidad del vídeo y del audio, y bajo consumo**.

La primera versión usará la HD60 S conectada por USB y buscará **1080p a 60 fps** cuando la PS5 entregue ese formato. Elgato documenta 1080p60 como entrada admitida por este modelo. Las pruebas se harán con 4K Capture Utility cerrado al usar ReCapture, manteniendo instalado el controlador de Elgato. [Especificaciones de la HD60 S](https://help.elgato.com/hc/es/articles/4409972421133-Elgato-Game-Capture-HD60-S-Especificaciones-T%C3%A9cnicas)

| Función | Comportamiento esperado |
| --- | --- |
| Inicio | Detecta la HD60 S y muestra la imagen automáticamente. |
| Ventana | Se puede mover y redimensionar junto al navegador. Conserva la proporción de la imagen y rellena el espacio sobrante en negro. |
| Pantalla completa | Doble clic o Ctrl+F para alternar. Esc devuelve la ventana a su posición y tamaño anteriores. |
| Audio | Reproduce el audio HDMI por la salida predeterminada del PC. El volumen se controla desde el mezclador de Windows y puede sonar a la vez que YouTube. |
| Estado y recuperación | Muestra un mensaje breve cuando falta imagen y reanuda la reproducción al volver la señal o reconectar la capturadora. |

Grabación, streaming, capturas de pantalla, filtros, superposiciones, selector de dispositivos y compatibilidad con otras capturadoras quedan fuera de la primera versión.

## Fase 1 · Probar vídeo y audio con la HD60 S

**Objetivo.** Confirmar que una aplicación propia puede recibir y reproducir ambos flujos con el controlador instalado en este portátil.

1. Comprobar que 4K Capture Utility muestra imagen y reproduce el sonido de la PS5. Anotar la configuración relevante de la consola y la pantalla para repetirla en la comparación. Cerrar la utilidad antes de abrir el prototipo.
2. Preparar una compilación x64 reproducible con C++, Win32 y el SDK de Windows. Crear una ventana básica y enumerar las fuentes DirectShow para identificar la HD60 S. Elgato documenta una fuente DirectShow específica para este modelo. Microsoft clasifica DirectShow como API heredada, así que empezaremos por esta vía por la compatibilidad documentada con la capturadora. [Guía de Elgato](https://help.elgato.com/hc/en-us/articles/360035843491-Elgato-Game-Capture-HD60-S-OBS-Studio-Setup) · [Documentación de Microsoft](https://learn.microsoft.com/en-us/windows/win32/directshow/about-directshow)
3. Enumerar los formatos que ofrece el controlador, solicitar 1080p60 y comprobar qué formato se negocia realmente. Reproducir el audio disponible de la capturadora en la salida predeterminada de Windows y anotar de dónde llega y en qué formato. [Enumeración de dispositivos en DirectShow](https://learn.microsoft.com/en-us/windows/win32/directshow/using-the-system-device-enumerator)
4. Observar qué cambia cuando se apaga la PS5 con el USB conectado, cuando se desconecta el USB y, si el controlador rechaza la apertura, qué error devuelve. Comprobar si el controlador sigue entregando fotogramas cuando falta HDMI. Repetir la apertura después de cerrar el prototipo para verificar que libera el dispositivo.

**Criterio para avanzar.** El prototipo abre la HD60 S, muestra imagen de la PS5, reproduce su audio y permite repetir el arranque. Quedan registrados el formato real, la salida de audio y los indicios disponibles para detectar pérdida de señal. Si falla la apertura o alguno de los flujos, el trabajo sigue en esta fase hasta identificar la causa o documentar un bloqueo. Solo se evaluará otra API si la prueba revela un problema concreto que impide seguir con DirectShow.

## Fase 2 · Medir y reducir el retardo

**Objetivo.** Saber si ReCapture mejora el retardo frente a 4K Capture Utility en el mismo equipo y mantener una reproducción estable.

1. Medir por turnos 4K Capture Utility y el prototipo. Mantener el mismo mando, escena, pantalla, frecuencia de refresco y modo de ventana. Si hay un móvil con cámara lenta, grabar el mando y la pantalla en el mismo plano y medir, para unas diez pulsaciones por aplicación, el intervalo entre la pulsación visible y el primer cambio visible en pantalla. Anotar mediana, rango y resolución temporal de la cámara. Esta prueba estima el retardo percibido al jugar de extremo a extremo.
2. Anotar el formato real, la fluidez, los saltos visibles y el uso de CPU, GPU y memoria durante una escena comparable. Comprobar si hay cortes de audio o si pierde sincronía conforme pasa el tiempo. Registrar también el consumo con la capturadora ausente.
3. Si el resultado lo pide, revisar primero las colas de presentación y las conversiones de vídeo. Cambiar una cosa por vez y conservar los cambios que mejoren el retardo de forma repetible sin provocar saltos visibles o desajustes de audio. Mantener 1080p60 como objetivo de la prueba.

**Criterio para avanzar.** Hay una comparación repetible y se ha elegido la configuración más rápida que se mantiene estable. Una diferencia menor que la resolución de la medición, o que no se repite, se registra como empate. Si el mejor resultado queda por detrás de 4K Capture Utility, documentar la diferencia y la causa si se conoce antes de decidir si merece la pena seguir optimizando.

## Fase 3 · Completar la ventana y la recuperación

**Objetivo.** Convertir el prototipo en una aplicación que pueda usarse a diario.

1. Integrar la vista de vídeo en la ventana redimensionable y la transición a pantalla completa. Verificar que los cambios de tamaño conservan la proporción y que Esc restaura la ventana.
2. Aplicar los estados que el controlador permita distinguir. Mostrar «Capturadora no encontrada» cuando la HD60 S no aparezca, «Sin señal» cuando se pueda determinar que falta la señal de vídeo y «Capturadora ocupada» cuando el error indique que otro programa la usa. Para errores ambiguos, mostrar «No se puede iniciar la captura». Una imagen negra por sí sola puede ser parte del juego.
3. Recuperar imagen y audio cuando vuelvan el dispositivo y la señal. Si se pierde el USB, liberar la sesión anterior antes de abrir otra. Espaciar los reintentos cuando no haya dispositivo y mantener la ventana operativa mientras se recupera.
4. Verificar que el volumen de ReCapture aparece en el mezclador y puede ajustarse de forma independiente mientras suena el navegador.

**Criterio para avanzar.** La ventana cumple los controles acordados y se recupera de la pérdida de HDMI y de USB sin reiniciar la aplicación. Si el controlador no distingue algún estado, queda registrado el comportamiento observado y el mensaje que verá el usuario.

## Fase 4 · Validar y entregar la primera versión

| Prueba en el portátil | Resultado esperado |
| --- | --- |
| Arrancar con la PS5 encendida | Aparecen imagen y audio sin intervención. |
| Arrancar con la PS5 apagada y encenderla | Se indica la falta de señal cuando puede detectarse y la reproducción empieza al volver. |
| Arrancar sin USB, conectar y repetir la desconexión en uso | El mensaje refleja la ausencia y el visor recupera imagen y audio al reconectar. |
| Redimensionar al lado de YouTube y alternar pantalla completa | La imagen mantiene su proporción, Esc restaura la ventana y los dos audios pueden sonar a la vez. |
| Jugar 30 minutos a 1080p60 y repetir la comparación de retardo | La aplicación responde, mantiene el audio sincronizado y conserva el rendimiento observado en la fase 2. |
| Cerrar y reabrir ReCapture y luego abrir 4K Capture Utility | La capturadora queda disponible tras cerrar cada aplicación. |

Entregar una compilación x64 de uso local y unas instrucciones breves para compilar, abrir y reconocer los estados. Registrar los resultados de las pruebas y cualquier limitación del controlador que afecte al uso.

## Cómo mantener el alcance

Trabajar en una fase a la vez. Al terminar cada fase, anotar el resultado observado, la decisión técnica y el siguiente paso. Si aparece una idea que no ayuda a cerrar el criterio de la fase actual ni corrige un requisito acordado, dejarla para después de la primera versión.

## Registro de la fase 1

- Windows detectó las fuentes DirectShow «Game Capture HD60 S» y «Game Capture HD60 S Audio». Una prueba de cinco segundos con salida descartada obtuvo vídeo YUY2 a 1920 × 1080 y 60 fps y audio PCM estéreo de 16 bits a 48 kHz. La muestra de audio contenía señal.
- El prototipo x64 abre las dos fuentes, presenta el vídeo con VMR-9 y conecta el audio al dispositivo predeterminado de Windows mediante DirectSound. En dos arranques de cinco segundos negoció los formatos anteriores y presentó 292 y 295 fotogramas, con 3 y 0 descartes en el renderizador, respectivamente. Ambas ejecuciones se cerraron con éxito.
- Quedan por comprobar la escucha en los auriculares o altavoces del portátil y el comportamiento del controlador al apagar la PS5 o desconectar el USB. La comparación de latencia pertenece a la fase 2.
- En la prueba de uso se observaron tirones ocasionales y una pantalla negra al poner la PS5 en reposo. Los tirones se reproducirán durante la fase 2. La pantalla negra al entrar en reposo se usará como caso de prueba para distinguir la pérdida de HDMI durante la fase 3.

### Compilar y ejecutar el prototipo

Desde la carpeta del proyecto, ejecutar en PowerShell:

```powershell
.\build.ps1
.\build\ReCapture.exe
```

La opción `--probe` comprueba la negociación y cuenta los fotogramas que presenta el renderizador durante cinco segundos por defecto. Se puede indicar la duración en segundos, por ejemplo `--probe 25`. La [guía de diagnóstico](README.md#diagnóstico) muestra cómo guardar el resultado de la versión de escritorio. Cerrar 4K Capture Utility y cualquier otra instancia de ReCapture antes de cada prueba.

El script usa LLVM-MinGW x64 en la carpeta local del usuario. Se puede pasar otra ubicación de LLVM-MinGW con `-Compiler 'C:\ruta\llvm-mingw\bin\clang++.exe'`. [LLVM-MinGW 20261117](https://github.com/mstorsjo/llvm-mingw/releases/tag/20261117)

## Registro de la fase 2

Con la PS5 encendida, se probaron las dos rutas de vídeo por turnos durante unos 25 segundos cada una. Ambas negociaron YUY2 a 1920 × 1080 y 60 fps y PCM estéreo a 48 kHz. Microsoft documenta que los pines de vista previa entregan muestras sin las marcas de tiempo de captura que pueden provocar descartes en la presentación. [Pines de captura y vista previa en DirectShow](https://learn.microsoft.com/en-us/windows/win32/directshow/directshow-video-capture-filters)

| Orden | Ruta de vídeo | Fotogramas presentados | Descartes del renderizador | Peor intervalo de aproximadamente 1 s |
| --- | --- | ---: | ---: | ---: |
| 1 | Captura directa | 1487 | 7 | 57,0 fps |
| 2 | Vista previa | 1495 | 0 | 59,0 fps |
| 3 | Vista previa | 1494 | 0 | 59,0 fps |
| 4 | Captura directa | 1491 | 2 | 58,0 fps |

ReCapture usa la salida de vista previa por defecto. Para repetir la comparación, usar `--probe 25` y `--probe 25 --direct-video` por turnos. Los contadores describen la presentación en el renderizador. La comparación del retardo desde el mando hasta la pantalla requiere la prueba física descrita en la fase 2.

### Consumo en este portátil

Se abrieron los visores por turnos con la PS5 encendida, en modo ventana y sin grabación. Se tomaron 12 muestras de memoria y GPU por aplicación durante unos 16 segundos, después de siete segundos de arranque. La CPU se expresa como porcentaje de los 12 procesadores lógicos. La GPU es la media del motor más activo en cada muestra para el proceso, y la RAM es el conjunto de trabajo residente.

| Visor | CPU media | RAM residente media | GPU, motor más activo |
| --- | ---: | ---: | ---: |
| ReCapture | 1,11 % | 244,6 MiB | 12,08 % |
| 4K Capture Utility 1.7.15 | 3,07 % | 487,7 MiB | 34,75 % |

En esa prueba, ReCapture presentó 1794 fotogramas en 30 segundos sin descartes del renderizador. Falta confirmar la fluidez durante una sesión de juego, la sincronía percibida del audio, el retardo comparativo y el consumo con la capturadora desconectada.

### Corrección del audio

En la prueba con audio activo, la HD60 S entregó bloques PCM de 480 muestras por canal a 48 kHz, equivalentes a 10 ms. Las marcas de tiempo entre bloques consecutivos variaban con frecuencia unos 2 ms respecto a ese intervalo. Con el reloj del grafo activado, DirectSound llegó a ajustar la reproducción a 48.600 Hz y reportó 127 interrupciones y 31 ms de silencio insertado en diez segundos.

ReCapture reproduce los bloques en directo según llegan. Se desactivó el reloj de presentación del grafo para que DirectSound deje de ajustar la frecuencia de reproducción. La captura sigue usando el PCM estéreo de 48 kHz de la HD60 S y la salida predeterminada de Windows. `--probe` muestra también las estadísticas de audio que expone el renderizador. [Ajuste de frecuencia en fuentes en directo de DirectShow](https://learn.microsoft.com/en-us/windows/win32/directshow/live-sources)

La compilación mantuvo activa y con señal la sesión de audio de ReCapture en el mezclador de Windows. En 60 segundos, DirectSound registró cero interrupciones, cero milisegundos de silencio insertado y una discontinuidad de la entrada de audio. El renderizador de vídeo presentó 3593 fotogramas a 1080p60 sin descartes. El usuario confirmó que la reproducción se oía bien al probar la corrección.

## Registro de la fase 3

El controlador de la HD60 S reporta el bloqueo de la entrada mediante `IAMAnalogVideoDecoder::get_HorizontalLocked`. Con la PS5 encendida devuelve 1 y en reposo devuelve 0, aunque la capturadora siga entregando fotogramas negros. ReCapture usa esta lectura para mostrar «Sin señal» y recupera la imagen cuando el HDMI vuelve a estar activo.

Al retirar el USB, ReCapture libera el grafo y muestra «Capturadora no encontrada». Al volver a detectar el dispositivo, abre una sesión nueva con vídeo y audio. Los reintentos se espacian tres segundos si la capturadora aún no está disponible. Si Windows devuelve un error explícito de uso compartido, se muestra «Capturadora ocupada». Los errores ambiguos se muestran como «No se puede iniciar la captura». [Notificaciones de desconexión en DirectShow](https://learn.microsoft.com/en-us/windows/win32/directshow/device-removal-notification)

En la prueba física con una sola instancia se observaron, por orden, «Sin señal» en reposo, señal activa al despertar la PS5, «Capturadora no encontrada» al retirar el USB y señal activa al reconectarlo. La ventana respondió en las cuatro transiciones. No se provocó un error explícito de capturadora ocupada en esta prueba.

La compilación final mantuvo 1080p60 durante 12 segundos sin descartes de vídeo ni cortes de audio registrados. Se probaron doble clic, Ctrl+F y Esc, incluida la restauración de la ventana maximizada. El mezclador de Windows mostró dos sesiones activas con controles de volumen independientes mientras ReCapture y una segunda aplicación reproducían a la vez.

## Registro de la fase 4

La compilación de entrega es un ejecutable de escritorio x64 que se abre sin consola. Sus importaciones corresponden a bibliotecas de Windows. Sigue usando el controlador de la HD60 S instalado en el equipo. La [guía de uso y compilación](README.md) incluye los controles, los mensajes de estado y el modo de diagnóstico.

En un arranque de la compilación de entrega con la PS5 encendida, ReCapture abrió vídeo YUY2 a 1920 × 1080 y 60 fps y PCM estéreo a 48 kHz. Se cerró la prueba y la aplicación volvió a abrir ambos flujos en la sesión de 30 minutos. Las pruebas físicas de reposo, reactivación y desconexión y reconexión de USB constan en la fase 3.

| Prueba sostenida | Resultado |
| --- | --- |
| Duración | 1800,16 s |
| Vídeo | 107 897 fotogramas presentados a un promedio de 59,94 fps, con cero descartes del renderizador |
| Audio | Cero interrupciones y cero milisegundos de silencio insertado. El contador de discontinuidades de entrada registró una. |
| Ventana | Respondió en las 60 comprobaciones. La respuesta más lenta fue de 16 ms. |
| CPU y memoria | 0,90 % de CPU media y entre 244,1 y 256,9 MiB de RAM residente |
| GPU | Entre 13 y 14 % en el motor más activo del proceso en seis muestras |

El usuario confirmó que la partida fue fluida, sin tirones ni pérdidas de audio. La comparación con 4K Capture Utility de la fase 2 recogió su percepción de menor retardo en ReCapture. El retardo entre el mando y la pantalla sigue sin una medición en milisegundos.

Tras cerrar ReCapture, 4K Capture Utility volvió a detectar la fuente y mostró «Fuente: 1080p59». Después se cerró la utilidad y ReCapture volvió a mostrar señal activa. Se comprobó que la vista de vídeo se ajustaba al redimensionar la ventana y se restauró el tamaño original. ReCapture quedó abierto.
