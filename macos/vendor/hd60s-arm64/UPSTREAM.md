# hd60s-arm64

Origen: https://github.com/adam8113/hd60s-arm64

Revisión: `67a16dfea96ab78562b20b7597251d3c9cae6e9b`

Copia de los componentes necesarios para abrir la HD60 S por USB y separar el flujo en vídeo YUY2 y audio PCM local. ReCapture añade a `src/start.cpp` la apertura sin toma forzada del USB y las notificaciones de estado durante la captura. En `src/demux.c` añade opciones para entregar cada bloque PCM inmediatamente y conservar un solo fotograma de vídeo en espera para la vista en directo. La licencia MIT y el aviso de copyright se incluyen en `LICENSE`.

`../..` contiene el script para compilar y empaquetar estos componentes con las herramientas de Xcode. El protocolo para recibir los flujos por un socket Unix está definido en `src/hd60s_ipc.h`.
