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

# Versión 1.0.1 · macOS support

## Objetivo y alcance

Añadir un visor nativo ARM64 para fuentes HDMI compatibles con la Elgato Game Capture HD60 S por USB 3. La PS5 y el Mac mini M4 con macOS 27.2 son el equipo de referencia para validar esta versión. El objetivo es recuperar la experiencia de Windows: apertura automática, vídeo 1080p60 con proporción conservada, audio HDMI por la salida predeterminada, ventana redimensionable, pantalla completa y recuperación de la captura. Mantener las prioridades de retardo, estabilidad y consumo. La compilación x64 de Windows sigue siendo una entrega de la versión.

## Fase 1 · Integrar la captura USB

La prueba del 21 de noviembre de 2026 confirmó que el Mac abre la HD60 S a velocidad SuperSpeed con el [controlador comunitario hd60s-arm64](https://github.com/adam8113/hd60s-arm64), compilado localmente como ARM64 desde el commit `67a16dfea96ab78562b20b7597251d3c9cae6e9b`. En cuatro segundos se obtuvieron 236 fotogramas completos de 1920 × 1080, tres incompletos y cero descartes en la cola del demultiplexor. Se obtuvieron 188 406 muestras por canal de audio PCM estéreo de 48 kHz con señal. Elgato documenta que la [HD60 S carece de soporte oficial en Apple Silicon](https://help.elgato.com/hc/es/articles/360052527791-Compatibilidad-con-Apple-Silicon).

1. Fijar la revisión del controlador, revisar la licencia MIT y conservar sus avisos al distribuirlo. Empaquetar los componentes USB y de demultiplexación que necesita ReCapture. Usar su salida de vídeo YUY2 y audio PCM local para evitar codificación intermedia.
2. Ejecutar la inicialización y la lectura USB fuera del hilo de interfaz. Verificar el arranque en frío, el acceso exclusivo al dispositivo y la liberación de recursos al cerrar o fallar. Verificar que el paquete firmado puede abrir el USB desde Finder con una cuenta normal.
3. Probar la lectura de bloqueo HDMI durante una sesión y tras volver del reposo. Usar la pérdida de USB y los errores explícitos de apertura para distinguir capturadora ausente, ocupada y fallo de inicio. Medir cuánto tarda la inicialización y la recuperación.

**Criterio para avanzar.** El proceso de captura empaquetable entrega fotogramas completos a 1080p60 y audio PCM estéreo de 48 kHz en arranques repetidos. Se identifican los estados que el controlador permite distinguir y se verifica que el dispositivo queda libre al salir.

## Fase 2 · Construir el visor nativo

1. Crear la ventana en AppKit y presentar los fotogramas con Metal, conservando la proporción y las bandas negras. Mantener una cola acotada y presentar el fotograma más reciente disponible. Comprobar el orden de color y los niveles con una imagen de referencia de la PS5.
2. Reproducir el PCM mediante Core Audio por la salida predeterminada. Añadir un control de volumen propio para ajustar la PS5 mientras suena otra aplicación. Usar los contadores de muestras y fotogramas de la captura como base temporal y medir cortes y deriva de audio.
3. Implementar doble clic y Ctrl+F para alternar pantalla completa, y Esc para restaurar la ventana. Mostrar los estados del visor en español y reintentar automáticamente tras la pérdida de HDMI o USB. Detener la sesión anterior antes de abrir otra y espaciar los reintentos cuando falte el dispositivo.
4. Añadir diagnósticos equivalentes a `--probe` y `--monitor`. Registrar el formato negociado, fotogramas completos e incompletos, descartes en cola, fotogramas presentados, interrupciones de audio y transiciones de estado. Diferenciar las métricas de captura y presentación del retardo entre mando y pantalla.

**Criterio para avanzar.** El visor arranca desde Finder, muestra la imagen y reproduce el sonido de la PS5. Los controles funcionan y la ventana responde durante la inicialización y la recuperación.

## Fase 3 · Validar y entregar

| Prueba | Criterio de aceptación |
| --- | --- |
| Arrancar con señal, sin señal HDMI y sin USB | El visor muestra el estado correspondiente y recupera imagen y audio cuando llega la señal o se conecta la HD60 S. |
| Poner la PS5 en reposo y despertarla, y retirar y reconectar el USB en uso | La ventana sigue respondiendo y la captura se recupera sin reiniciar ReCapture. |
| Cerrar y reabrir el visor, e intentar abrir una segunda instancia | El primer proceso libera el dispositivo al salir. Un error explícito de acceso exclusivo se muestra como «Capturadora ocupada». |
| Redimensionar, alternar pantalla completa y ajustar el volumen con otra aplicación sonando | Se conservan la proporción, la posición y el tamaño de la ventana al restaurarla. Los volúmenes se pueden ajustar de forma independiente. |
| Jugar 30 minutos a 1080p60 | La reproducción se mantiene fluida y el audio conserva la sincronía. Se registran los contadores y el uso de CPU, GPU y memoria con señal y sin capturadora. |
| Medir el retardo entre el mando y la pantalla | Repetir el método de cámara lenta del plan de Windows con la misma escena, pantalla y frecuencia cuando sea posible. Registrar mediana, rango y resolución temporal en ambos equipos, y distinguir los resultados medidos de la percepción al jugar. |
| Validar la entrega de Windows | Recompilar el ejecutable x64 y repetir el arranque, la reproducción y el cierre con la HD60 S. |

Entregar `ReCapture.app` para ARM64 con sus componentes de captura, la versión x64 para Windows y las instrucciones de compilación y uso para ambos sistemas. Documentar el requisito de USB 3, las limitaciones observadas y el procedimiento de diagnóstico. Comprobar la firma del paquete, incluidos los binarios auxiliares. Si la entrega se distribuye fuera del equipo local, verificar también la notarización y la apertura de la descarga en otro Mac compatible.

### Registro de la integración USB en macOS

Se incorporó la revisión fijada del controlador con su licencia MIT y los datos de inicialización. `./macos/build-capture.sh` genera los dos binarios ARM64 y copia los recursos en `build/macos/hd60s`. La prueba de cuatro segundos con el paquete en el Mac mini entregó 234 fotogramas completos, dos incompletos y cero descartes en la cola del demultiplexor, además de 187 648 muestras de audio por canal. El acceso USB se probó desde línea de comandos con la PS5 encendida.

El paquete de diagnóstico se genera con `./macos/build-probe.sh` y se abre desde Finder en `build/macos/ReCapture Probe.app`. El paquete y sus auxiliares llevan firma ad hoc para la prueba local. La inicialización y la captura se ejecutan en procesos auxiliares gestionados por una operación en segundo plano. El cierre solicita cancelar la operación y espera a que terminen los auxiliares.

Al abrir el paquete mediante Launch Services con la cuenta local, capturó 240 fotogramas completos y 191 074 muestras de audio por canal en cuatro segundos. El demultiplexor registró dos fotogramas incompletos y cero descartes en cola. Al lanzar dos instancias simultáneas, una mostró «Capturadora ocupada» mientras la otra siguió capturando. Queda por comprobar el cierre durante una captura con hardware y la lectura del estado HDMI al entrar y salir del reposo.

El auxiliar abre el USB sin tomar por la fuerza un dispositivo ocupado. Distingue la ausencia y los errores explícitos de acceso exclusivo de un fallo genérico. Durante la captura sondea cada 500 ms el indicador de validez AVI InfoFrame de la entrada HDMI. Se eligió este indicador después de observar que el registro de bloqueo `0x55` devolvía `0x7f` con vídeo activo en esta unidad.

Con la PS5 encendida, el visor de diagnóstico mostró «Señal HDMI activa» en la primera lectura, unos 0,2 s después de lanzar el proceso de captura. Se pidió el cierre normal durante una prueba de 30 segundos. La aplicación salió y, al abrir otra instancia, esta obtuvo 239 fotogramas completos y 191 072 muestras por canal en cuatro segundos, con un fotograma incompleto y cero descartes en cola. Para observar las transiciones en una ventana más larga, ejecutar `open -n "build/macos/ReCapture Probe.app" --args 90`. Queda pendiente comprobar si el indicador AVI se limpia al entrar en reposo y vuelve al despertar la PS5, así como medir la desconexión y reconexión físicas del USB.

### Registro del visor de vídeo en macOS

`./macos/build-probe.sh --viewer` genera `build/macos/ReCapture.app`. El visor recibe los fotogramas YUY2 del demultiplexor por una tubería local, conserva solamente el más reciente que espera presentación y lo convierte a RGB con Metal. La ventana ajusta la imagen a 16:9 y rellena en negro el espacio sobrante.

Con la HD60 S y la PS5 conectadas al Mac mini, Metal confirmó la presentación del primer fotograma y del número 240 enviado al renderizador. Se verificó la firma local de los paquetes del visor y del diagnóstico. Quedan pendientes la comprobación visual del color con una referencia y las pruebas de audio, pantalla completa y recuperación del visor.

### Registro del audio en macOS

El visor reproduce el PCM estéreo de 48 kHz mediante AVAudioEngine por la salida predeterminada de macOS. La cola admite hasta cinco bloques de 10 ms y el control «Volumen» ajusta el nivel de ReCapture dentro de la aplicación. En una prueba con la PS5 y la HD60 S activas, Core Audio confirmó la reproducción del primer bloque y del bloque 400 programado, mientras Metal confirmó la presentación del primer fotograma y del número 240 enviado. Quedan por comprobar la escucha, el control de volumen con otra aplicación sonando, los cortes y la sincronía en una sesión larga.

Tras observar cortes audibles, se cambió la reproducción por bloques programados a una fuente de audio continua con un búfer circular. El demultiplexor entrega cada bloque PCM sin esperar a llenar un búfer de escritura. La reproducción acumula inicialmente 60 ms y ajusta suavemente el ritmo de lectura según la ocupación para compensar la diferencia entre relojes. En una prueba de 40 segundos con la PS5, el búfer registró cero vaciados y cero desbordamientos. Queda pendiente confirmar de oído el resultado.

El control de volumen empieza oculto. Aparece sobre el vídeo al mover el ratón dentro de la ventana, se oculta tras cinco segundos sin movimiento y también se puede mostrar u ocultar con ⌘B.

El usuario confirmó que el audio se escucha bien tras la corrección. El visor ya alterna la pantalla completa con doble clic o Ctrl+F y vuelve a la ventana con Esc. Una prueba local de AppKit con eventos sintéticos verificó ambos controles y la restauración de la posición y el tamaño.

Cuando la captura termina, el visor espera tres segundos y abre una sesión nueva tras liberar la anterior. Cuando el controlador informa de pérdida de HDMI, el visor muestra «Sin señal HDMI», oculta el vídeo y silencia la captura hasta que vuelve la señal. Para verificar el reintento se detuvo el auxiliar USB mientras la PS5 estaba activa. La misma instancia de ReCapture recuperó la señal unos cinco segundos después, incluida la inicialización de la capturadora. Queda pendiente comprobar el reposo y reactivación de la PS5 y la desconexión y reconexión físicas del USB.

### Corrección de memoria al alternar pantalla completa

Tras un cierre reportado al alternar repetidamente entre ventana y pantalla completa, se comprobó que la memoria crecía de forma sostenida durante la reproducción. El visor reutiliza ahora los búferes de lectura de vídeo y PCM y una textura de Metal, mantiene la superficie de presentación a 1080p y pausa el dibujo durante la animación de AppKit.

En una prueba con la PS5 activa, el visor completó 30 transiciones y restauró la posición y el tamaño originales. La memoria residente pasó de 99,5 MiB al arrancar a 105,0 MiB tras los primeros cambios y quedó en 105,3 MiB al final, incluso después de 15 segundos más de reproducción. El registro del sistema no permitió confirmar la causa exacta del cierre anterior.

### Fluidez, retardo interno y calidad de vídeo

El demultiplexor conserva como máximo un fotograma de vídeo en espera para la vista en directo. El visor pide dibujar cuando llega un fotograma, reutiliza la superficie de presentación 1080p y mantiene como máximo dos superficies de salida de Metal. El vídeo SDR conserva el detalle de luminancia del YUY2 y usa interpolación lineal para suavizar los bordes de color y para escalar la imagen a la ventana.

Se comparó el dibujo periódico a 60 Hz con el dibujo al recibir cada fotograma, usando el mismo procesamiento de imagen y la PS5 activa en el Mac mini. En dos tandas de 300 presentaciones por modo, el dibujo periódico dio 51,8 y 52,1 fps, con 32,6 y 35,1 ms de media entre la recepción del fotograma completo por el visor y su presentación. El dibujo al recibir el fotograma dio 60,0 fps en ambas tandas, con medias de 29,3 y 24,5 ms. Este intervalo excluye el mando, la consola y la captura USB anterior a la recepción por el visor. Sigue pendiente medir el retardo físico y comprobar el color con una imagen de referencia.

Tras recibir comentarios sobre la nitidez y los tirones, se añadió un realce moderado de luminancia y una tercera superficie reutilizable para el compositor, con un solo comando de vídeo en vuelo. La barra y el cursor se ocultan tras tres segundos. Una tanda visible de 300 presentaciones alcanzó 60,0 fps y el demultiplexor entregó cerca de 60 fps sin descartes durante la comprobación. Queda pendiente una comparación sostenida con la salida HDMI usando la misma escena.

El visor de macOS desactiva el reposo automático del sistema y de la pantalla mientras presenta vídeo. Libera esa actividad al perder la señal o cerrar el visor. El alcance del proyecto abarca otras fuentes HDMI compatibles con la HD60 S.
