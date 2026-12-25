# ESP Power Guardian

Versión estable **1.3.16** para ESP32-S3. El USB Host espera a que el cliente y la tarea
de eventos estén listos antes de activar el puerto (~12 s). Los informes
Interrupt empiezan hacia los 17 s y las consultas HID hacia los 22 s.
Comprueba `usb_port_ms`, `usb_new` y `usb_opens` en `/api/status`.
La recuperación específica tras OTA requiere que la versión de origen
haya guardado el contexto del SAI (a partir de 1.3.16-dev).

Con la candidata y el APC BX700U-GR se verificó la transición
`OL → OB DISCHRG → OL` en la web y NUT con informes Feature e Interrupt.

Para actualizar por OTA usa [ESP-Power-Guardian-1.3.16.bin](https://github.com/rafasanz/ESP-Power-Guardian/releases/download/v1.3.16/ESP-Power-Guardian-1.3.16.bin).
Es una imagen de aplicación, no una imagen completa para placas sin programar.
Tras reiniciar, espera al menos 30 s antes de evaluar el estado del APC:
NUT puede indicar `OFF` mientras aún no hay datos válidos. Comprueba en
`/api/status` que `data_valid` sea verdadero y `internal_comm_lost` sea 0.

En 1.3.15 el APC podía quedar sin detectar tras la OTA. En dos actualizaciones
consecutivas a la candidata 1.3.16 se detectó al primer intento, sin RESET.
En la segunda, `ota_context: 1` y `pre_ota_usb: "051d:0002"` confirmaron
la identidad previa. No fue necesario activar los reintentos de recuperación.
La falta de detección USB es distinta de `CommunicationLost` en un SAI ya detectado.

Firmware libre para ESP32-S3 que supervisa un sistema de alimentación
ininterrumpida (SAI) mediante USB Host y publica su estado en la red local.

El proyecto está desarrollado para la placa ESP32-S3 Super Mini con LED RGB
WS2818 en GPIO48. La comunicación USB y la alimentación de la placa son
independientes: el SAI se conecta al USB nativo y el ESP32 debe recibir 5 V por
los pines `5V` y `GND` cuando el puerto del SAI no entrega alimentación.

## Funciones actuales

- USB Host en ESP32-S3 y controlador Qx/Cypress para `0665:5161`.
- Controlador HID Power Device para APC BX700U-GR (`051d:0002`).
- Sondeo de estado `Q1` con una única transacción pendiente y cebado Cypress
  compatible mediante `QGS`, `QS`, `F` e `I` cuando el puente devuelve un eco.
- Caducidad de datos: un estado antiguo nunca se conserva como `OL` válido.
- Supervisor de frescura independiente, watchdog de la tarea USB y reinicio
  controlado ante consultas o controladores bloqueados.
- Estado de alimentación, tensiones, frecuencia, carga, batería y autonomía.
- Servidor NUT compatible con `aionut 4.3.4` y la integración oficial de Home
  Assistant.
- Interfaz web en español con Resumen, Datos técnicos, Ajustes e Información.
- Configuración Wi-Fi inicial mediante punto de acceso.
- Búsqueda asíncrona de redes Wi-Fi desde la propia interfaz.
- DHCP por defecto e IP fija opcional.
- AP de recuperación: se apaga tras conectar al Wi-Fi y reaparece si la conexión
  guardada no puede recuperarse.
- Actualizaciones OTA desde el navegador con reinicio automático y modo de
  mantenimiento para que el watchdog USB no interrumpa la escritura del firmware.
- Historial persistente de los diez últimos cortes eléctricos.
- Historial persistente e independiente de pérdidas, recuperaciones,
  desconexiones y reinicios de comunicación.
- Servidor HTTP/JSON para consulta e integración local.
- LED RGB con colores, brillo y parpadeo configurables por estado.
- Apariencia configurable: modo, tema, tipografía, tamaño, espaciado y bordes.
- Nombre de dispositivo configurable, anunciado como hostname DHCP y utilizado
  también por el punto de acceso de recuperación.

## Primera configuración

1. Alimenta el ESP32-S3.
2. Conéctate al AP `ESPGuardian-XXXX`, donde `XXXX` son los cuatro últimos
   dígitos de la MAC.
3. Abre `http://192.168.4.1`.
4. En **Ajustes**, busca y selecciona la red Wi-Fi, introduce su contraseña y
   conserva **DHCP (automática)**.
5. Guarda la configuración. El ESP32 se reiniciará y el router le asignará una
   dirección.
6. Accede mediante esa dirección. El router también mostrará el dispositivo con
   su nombre, que puede cambiarse desde **Ajustes**.
7. Opcionalmente, configura una IP fija. Dejar vacía la contraseña conserva la
   que ya está guardada.

El AP se desactiva cuando la conexión Wi-Fi funciona. Si el ESP32 no consigue
conectarse, el AP vuelve a estar disponible como mecanismo de recuperación.

## Home Assistant mediante NUT

Añade la integración oficial **Network UPS Tools (NUT)** con estos datos:

- Host: dirección IP del ESP Power Guardian.
- Puerto: `3493`.
- Usuario: vacío.
- Contraseña: vacía.

El servidor anuncia por defecto un SAI con el nombre `guardian-XXXX`, donde
`XXXX` son los cuatro últimos dígitos de la MAC. Este nombre puede cambiarse en
**Ajustes** antes de añadir la integración a Home Assistant y debe ser único en
cada instalación. El servidor publica información del dispositivo, MAC,
firmware y variables eléctricas. Mientras no haya un SAI
conectado o los datos Qx estén obsoletos, `ups.status` se publica como `OFF` y
las variables eléctricas antiguas dejan de anunciarse.

### Entidades duplicadas tras actualizar

La [integración NUT de Home Assistant](https://github.com/home-assistant/core/blob/dev/homeassistant/components/nut/__init__.py)
combina fabricante, modelo y serie para identificar el SAI. Al pasar de
`ESP Power Guardian / ESP32-S3 UPS Gateway` a `APC / Back-UPS XS 700U`,
la serie sigue siendo la MAC del ESP, pero cambia el identificador de las
[entidades](https://github.com/home-assistant/core/blob/dev/homeassistant/components/nut/entity.py).
Pueden coexistir sensores activos y antiguos con el mismo nombre.

Desde 1.3.7, NUT espera al primer modelo HID reconocido o a la primera
lectura Qx válida. Guarda fabricante y modelo en NVS (`guardian/nut_id_v1`)
y mantiene la MAC como serie. Sin USB sigue anunciando esa identidad y
`OFF`, sin medidas antiguas. La web muestra el equipo detectado en vivo.
La identidad queda vinculada al ESP incluso si sustituyes el SAI y no
elimina duplicados existentes. Al migrar desde una versión que anunciaba
un modelo genérico puede haber un cambio inicial de identificadores.

1. Con el SAI conectado, comprueba en `/api/status` que `data_valid` sea
   verdadero y que fabricante y modelo sean correctos.
2. En **Ajustes → Dispositivos y servicios → Entidades**, filtra por NUT y por
   el dispositivo afectado. Comprueba la MAC y que no haya dos entradas para
   el mismo servidor. Compara los identificadores y los valores con la web.
3. Conserva los sensores que se actualizan. Revisa paneles, scripts y
   automatizaciones antes de cambiar referencias. Deshabilita primero los
   antiguos; elimina solo los que Home Assistant confirme que la integración
   ya no proporciona. No basta con que aparezcan como «No disponible».
4. Los diagnósticos deshabilitados no son duplicados por defecto. Si faltan
   autonomía o tensión de batería, busca sus entidades actuales y habilítalas
   si NUT publica `battery.runtime` o `battery.voltage`, respectivamente.

### Detección rápida de cortes

El ESP32 consulta el SAI cada segundo y el servidor NUT responde inmediatamente
con el estado vigente. Home Assistant, sin embargo, sondea por defecto la
integración NUT cada 60 segundos; por ello un corte breve puede empezar y acabar
entre dos actualizaciones sin quedar registrado.

Para recibir los cambios en unos dos segundos sin generar sondeo innecesario:

1. En **Ajustes → Dispositivos y servicios → NUT**, abre el menú de la entrada.
2. En **Opciones del sistema**, desactiva **Habilitar sondeo para
   actualizaciones**.
3. Crea una automatización que solicite la actualización de una entidad de esa
   integración cada dos segundos. Todas las entidades del mismo SAI comparten
   el coordinador NUT, por lo que actualizar `sensor.guardian_status` renueva en
   la misma consulta batería, tensiones, carga, frecuencia y diagnósticos:

```yaml
alias: SAI entrada - Actualización NUT cada 2 segundos
description: >-
  Actualiza cada 2 segundos la integración NUT correspondiente al ESP32-S3
  situado en la entrada. Aunque la acción utiliza únicamente la entidad
  sensor.guardian_status, todas las entidades de este SAI se actualizan en la
  misma consulta porque comparten el coordinador de datos de la integración NUT.
triggers:
  - trigger: time_pattern
    seconds: "/2"
conditions: []
actions:
  - action: homeassistant.update_entity
    target:
      entity_id: sensor.guardian_status
mode: single
```

El estado publicado es `OL` con alimentación de red, `OB DISCHRG` funcionando
con batería y `OB LB DISCHRG` cuando además la batería está baja. Para ejecutar
una acción solo si el corte persiste, utiliza un disparador de estado con
`for: "00:03:00"`; la recuperación a `OL` cancela automáticamente ese
temporizador.

## Estabilidad USB/Qx

Los Salicru SPS ONE que utilizan el puente Cypress `0665:5161` pueden bloquear
ocasionalmente el endpoint de entrada al entregar una trama mayor que los ocho
bytes declarados. El firmware trata explícitamente esta situación:

1. Consulta el estado `Q1` sin solapar peticiones. Si el informe de entrada es
   el eco del comando saliente, cierra esa lectura y rota consultas de cebado
   hasta que el puente entrega la trama Q1 pendiente.
2. Exige que la respuesta completa llegue dentro de 2,5 segundos.
3. Considera obsoletos los datos que superan cuatro segundos sin renovación. Un
   supervisor independiente aplica esta caducidad aunque la tarea USB se haya
   detenido, y NUT, web y LED incorporan además su propia barrera de frescura.
4. La recuperación del endpoint `0x81` no ejecuta operaciones síncronas que
   puedan bloquear la monitorización. Espera hasta quince segundos el callback
   pendiente del puente Cypress y solo reinicia de forma controlada si la
   transferencia continúa huérfana. Durante esa espera, los datos caducan a los
   cuatro segundos y web, NUT y LED dejan de publicar un estado antiguo.
5. Un watchdog separado vigila el latido de la tarea USB. Los datos se marcan
   como no fiables a los cuatro segundos, pero el reinicio completo solo se
   utiliza si la tarea no avanza durante treinta segundos.
6. Si se producen tres desbordamientos consecutivos o seis fallos seguidos,
   reinicia de forma controlada el ESP32 y, con ello, el controlador USB.
7. Limita a tres los reinicios consecutivos para evitar bucles de arranque. El
   contador solo vuelve a cero después de cinco minutos de comunicación
   continuada sin fallos; una lectura válida aislada no oculta un bloqueo
   recurrente.

La secuencia de escritura y lectura sigue el orden del subcontrolador Cypress
de NUT: primero `SET_REPORT` y, tras completarse, lectura del endpoint `0x81`.
Esto evita interpretar un informe saliente como una respuesta del SAI.

El LED solo utiliza el color de alimentación de red cuando existe una lectura
reciente. Durante una recuperación usa el estado de inicio y, si la
comunicación queda obsoleta, el estado configurado para SAI desconectado.

Un fallo de comunicación no se registra como corte eléctrico. Si el SAI estaba
funcionando con batería cuando se pierde la comunicación, el corte permanece
abierto hasta que una lectura válida confirme que volvió la red.

## Estados del LED

| Estado | Color inicial | Comportamiento inicial |
| --- | --- | --- |
| Iniciando | Azul puro | Fijo |
| Alimentación de red | Verde puro | Fijo |
| Funcionando con batería | Naranja | Fijo |
| Batería baja | Rojo | Parpadeo |
| Alarma | Rojo | Doble destello |
| SAI desconectado | Rojo | Parpadeo |
| Comunicación obsoleta | Morado | Parpadeo |
| Recuperación USB | Azul | Parpadeo |

Los ajustes de color, brillo y parpadeo se guardan en NVS. Los estados
configurables pueden previsualizarse durante cinco segundos desde Ajustes.

## API HTTP

La interfaz **Información** documenta los endpoints disponibles:

- `GET /api/status`
- `GET /api/hid/report-descriptor` (descriptor HID binario en memoria, 404 si no está disponible)
- `GET /api/hid/raw` (último ciclo completo en RAM, ms desde arranque,
  F = Feature, I = Input, ID decimal, estado USB y hasta ocho bytes hex
  por informe incluido el ID). No implica una nueva consulta USB.
- `GET /api/outages`
- `GET /api/communication-events`
- `GET /api/network`
- `GET /api/wifi/scan`
- `POST /api/wifi`
- `GET /api/led`
- `POST /api/led`
- `POST /api/led/test`
- `POST /api/ota`

Desde 1.3.5, `inputs` conserva los últimos 12 paquetes de interrupción
con secuencia y tiempo desde arranque. `armed` indica una lectura pendiente.
`input_count` y `feature_count` cuentan los paquetes recibidos por canal.
`unchanged_ms` mide cuánto tiempo llevan iguales los informes consultados.
Desde 1.3.6-dev, si el APC indica `CommunicationLost`, se invalidan las
lecturas, se conserva el diagnóstico `internal_comm_lost: 1` y NUT anuncia
`OFF` sin medidas eléctricas. No se registra un corte por este motivo.
Desde 1.3.15, tras 30 s de comunicación HID perdida u obsoleta, el
cliente deja de enviar solicitudes y espera hasta 12 s para drenar las
transferencias. Si termina el cierre, el daemon desinstala y reinstala USB
Host con la misma secuencia escalonada que en el control manual. No se
ordena reiniciar el SAI. El intento se registra en el historial y en
`host_auto_attempts`; `host_cycles` incluye también ciclos manuales y por
bus vacío. No se reintenta hasta observar 60 s de lecturas válidas.
No se activa por valores constantes, una parada manual o una OTA. Si
el APC indicó pérdida interna se exige una lectura válida que la descarte.
Los eventos de interrupción no sustituyen por sí solos al estado periódico.

Para registrar la API, HID y NUT en el ordenador durante una prueba:
`python tools/watch_hid.py IP NOMBRE_NUT DIRECTORIO_EXISTENTE SEGUNDOS`.
El archivo JSONL registra también los fallos de lectura. El muestreo HTTP
puede repetir o saltar ciclos. Las tres consultas no son simultáneas.

La API no incorpora autenticación y debe utilizarse únicamente dentro de una
red local de confianza.

`GET /api/status` incluye, además de las medidas, la edad del último dato y del
último error, fallos consecutivos, recuperaciones del endpoint, reinicios
automáticos y último resultado de transferencia USB.

**Datos técnicos → Dispositivo** muestra el motivo del último reinicio.
La API de estado devuelve `reset_reason` y `reset_reason_code` de ESP-IDF.
La causa corresponde al arranque actual. `SW` incluye reinicios por OTA
y reinicios solicitados por el firmware. `POWERON` indica un encendido,
sin identificar por sí solo el origen de la interrupción. `BROWNOUT`
indica que el ESP detectó una caída de tensión.

Desde 1.3.8-dev, tras un reinicio de software se espera 1,5 s antes de
iniciar el host USB. Sin dispositivo abierto se consulta cada dos segundos
la lista de direcciones ya enumeradas, incluso si se perdió el aviso de
conexión. Esto no reinicia ni alimenta el SAI. La desconexión tiene prioridad
sobre las nuevas consultas y el cierre espera a las transferencias pendientes.
Desde 1.3.9-dev, tras un `TASK_WDT` o `INT_WDT`, `usb_phase_before_wdt`
muestra la última fase del cliente USB conservada en memoria RTC, no la
identidad de la tarea que causó el fallo. Las tareas USB comparten núcleo
con la interrupción del host y el servicio del bus tiene prioridad sobre
el cliente. Tras una desconexión se procesan eventos durante al menos
150 ms antes de liberar la interfaz, sin enviar nuevas transferencias.
Las copias de diagnóstico usan un mutex de tareas, no secciones críticas.
Ambos watchdogs conservan sus umbrales.

En 1.3.12, tras 15 s sin dispositivo enumerado, el cliente se retira
y el daemon libera los dispositivos y reinstala USB Host una vez por
episodio. No corta la alimentación física del APC. Si hay CommunicationLost
con el dispositivo abierto, reduce
el sondeo HID a un ciclo cada 3 s. NUT libera el búfer antes de eliminar la tarea.
LED predeterminado: desconectado rojo intermitente, comunicación obsoleta
morado intermitente, recuperación azul intermitente, alarma doble destello.

`GET /api/status` añade heap libre y mínimo, tareas, mínimos de pila en bytes,
edad de actividad de cliente y daemon USB (ms), reinstalaciones correctas
(`host_cycles`) y error (`host_error`). `GET /api/boots` lista en NVS los
12 últimos arranques desde esta versión, empezando por el más reciente.
Fase y evento del bus son índices de Phase y BusEvent en usb_monitor.cpp
(255: no disponible), no un volcado de la excepción.

Desde 1.3.11-dev la aplicación usa UART0 a 115200 para la consola, sin
consola secundaria y con USB Serial/JTAG desactivado al arrancar. El PHY
interno queda para USB Host. `usb_console_isolated: true` en `/api/status`
confirma la configuración de compilación, no el estado eléctrico del bus.
No se modifican eFuses ni los tiempos de los watchdogs. Para volver a grabar
por USB, entra manualmente en modo descarga (BOOT y RESET) si el PC no
detecta el puerto. Esta prueba aísla una posible interferencia; no demuestra
que la consola causara los reinicios.

Desde 1.3.10-dev, `/api/status` informa de `idf_version`. Tras un watchdog
también devuelve `usb_event_before_wdt`: último cambio de estado del bus
registrado por el cliente, independiente de la fase de ejecución. Estos
datos no sustituyen una traza de pila. ESP-IDF 5.5.5 incluye la
[corrección de Espressif para el cierre con eventos pendientes](https://github.com/espressif/esp-idf/commit/63f020f8e233d28b01d1f2018d4b976069839115).

`GET /api/status` y `GET /api/network` incluyen el nombre del dispositivo y el
nombre del SAI anunciado por NUT. Para cambiarlos, envía `device_name` y
`nut_name` junto con el resto de campos de `POST /api/wifi`; ambos se conservan
en NVS y se aplican después del reinicio.

El servidor usa la MAC del ESP como número de serie en NUT.
El APC comunica por USB el nombre Back-UPS XS 700U
(referencia probada BX700U-GR). El nombre Salicru SPS ONE corresponde al
perfil Qx instalado, no permite identificar otros SAI con el mismo puente.
La variable `ups.alarm` contiene texto en español. Una automatización debe
comparar el contenido, ya que el estado normal también incluye texto
(`Sin alarmas`). La pérdida de datos se indica como `Sin datos del SAI`.

## Compatibilidad de SAI

El Salicru SPS ONE (`0665:5161`) utiliza Qx/Megatec sobre un puente Cypress.
Para el APC BX700U-GR (`051d:0002`), el ESP lee el descriptor HID y consulta
informes de entrada y de características mediante GET_REPORT. No envía
órdenes de apagado ni modifica la configuración del SAI.

El lector de `main/hid_power.h` interpreta los usos de Power Device y
Battery System. Para incorporar otro SAI HID, verifica su identificador,
interfaz y descriptor antes de habilitarlo en `open_device`. Comprueba en
particular la fuente de alimentación, unidades y escalas. Los dispositivos
desconocidos permanecen sin soporte.

En `/api/status`, comprueba primero `data_valid`. Para HID, `measurements`
indica qué campos se han leído en el ciclo actual (máscara de bits: entrada 1,
salida 2, tensión de batería 4, frecuencia 8, carga 16, porcentaje de batería
32 y autonomía 64). Ignora los valores sin su bit activo. NUT omite esos campos.

`capabilities` utiliza la misma máscara para las medidas declaradas y
`estimated` para las calculadas por el ESP. En Qx son estimaciones el porcentaje
de batería y la autonomía. En el APC ambos proceden del SAI.

El descriptor del BX700U-GR probado (1029 bytes, 60 IDs de informe) no declara
frecuencia ni tensión de salida estándar. El informe 22 incluye presencia
de batería, sustitución y sobrecarga. El bit CommunicationLost puede aparecer
incluso cuando llegan paquetes nuevos que repiten valores antiguos.
La caducidad USB se comprueba por separado. Los informes 48, 50, 51, 82 y 23
aportan entrada nominal, límites de transferencia, potencia activa nominal
y umbral de autonomía. La potencia nominal no es el consumo instantáneo.

Prueba local del lector con el descriptor real, informes simulados y la
secuencia de red, batería y recuperación observada en los informes 19, 6 y 22:

```shell
g++ -std=c++17 -Imain tests/apc.cpp -o test-apc
./test-apc
```

### APC BX700U-GR: reinicio de la electrónica (Brain Dead Reset)

Si el APC deja de detectarse por USB o los valores permanecen congelados
incluso al cambiar de alimentación, comprueba el cable y revisa
`internal_comm_lost` en `/api/status`. Un valor de 1 es una pista, no una
prueba por sí solo. En el equipo probado, reiniciar el ESP no bastó.

**El procedimiento interrumpe el suministro a las cargas.** Apaga de forma
segura los equipos conectados. No abras la carcasa ni manipules bornes
internos. Si no identificas el desconectador de batería accesible al usuario,
detente y consulta al servicio técnico. No es un remedio para el aviso de
sustitución de batería.

Procedimiento para Back-UPS según [Schneider Electric, FA158947](https://www.se.com/us/en/faqs/FA158947/):

1. Desconecta todos los equipos de las salidas del SAI y retira el cable USB.
2. Desenchufa el SAI de la toma de red.
3. Desconecta la batería mediante el desconectador previsto por el fabricante.
4. Con red y batería desconectadas, mantén pulsado el botón de encendido
   del **SAI** durante **5 segundos** y suéltalo.
5. Vuelve a conectar la batería.
6. Enchufa el SAI a una toma de red en buen estado y enciéndelo.
7. Reconecta el USB al ESP32. Comprueba `hid: true`, `data_valid: true`,
   `internal_comm_lost: 0` y la actualización de las medidas. Verifica
   que NUT indique `OL` con red y que no haya alarmas antes de reponer las cargas.

## Compilación

Actualiza `version.txt` en la raíz. En un entorno nativo de ESP-IDF 5.5.5
con las herramientas de Espressif activadas, usa:

```shell
idf.py -D IDF_TARGET=esp32s3 build
```

La imagen OTA es `build/esp_power_guardian.bin`. No uses el bootloader
ni el archivo de particiones para OTA. Copia la imagen fuera del directorio
de compilación antes de limpiar y verifica su versión.

En Windows, `platformio.ini` fija Espressif32 6.13.0, ESP-IDF 5.5.5 y las
herramientas 14.2.0+20260121. En esta combinación `pio run` puede fallar
con `No closing quotation` al interpretar los parámetros de CMake. Si ya
generó `build.ninja`, ejecuta `ninja -C C:/espguardian/esp32-s3-super-mini app`
con el entorno de ESP-IDF y el módulo Python esptool disponible. La imagen
queda en `C:/espguardian/esp32-s3-super-mini/esp_power_guardian.bin`.

En 1.3.16 el arranque escalonado inicia USB Host a los 10 s y activa el
puerto hacia los 12 s. En el APC, Interrupt comienza hacia los 17 s, las
primeras consultas HID hacia los 22 s y el sondeo normal hacia los 27 s.
No se supervisa el SAI durante la espera inicial. En Datos técnicos se puede
detener y reanudar USB Host sin reiniciar la placa. Reanuda antes de otra OTA.
`GET /api/usb/boot` conserva los tiempos desde el arranque (ms, cero si no se
observó) y los primeros 64 paquetes Interrupt (hasta 8 bytes por paquete).
El sondeo normal conserva red, batería y alarmas cada segundo; carga, frecuencia
y salida cada 10 s y parámetros nominales cada 5 min. Los informes extra se
solicitan para un ciclo desde Datos técnicos. El último ciclo aparece en
`/api/hid/raw`. Limita el acceso a la red local de confianza.

Desde 1.3.13-dev el receptor OTA detiene las consultas, drena transferencias,
libera la interfaz y espera a que el daemon desinstale USB Host antes de
escribir la imagen. Si en 12 s no se confirma el cierre, devuelve HTTP 503.
El LED parpadea en cian durante el mantenimiento. Si falla la recepción,
validación o activación, solicita reinstalar el controlador y reanudar el sondeo.
No se corta físicamente la alimentación del SAI. La primera actualización
desde 1.3.12 sigue utilizando el receptor antiguo.

En Datos técnicos, `last_ota_stage` muestra la última fase guardada en NVS
leída al arrancar. `last_twdt_tasks` identifica las tareas en ejecución en
ambas CPU durante la última captura disponible de TASK_WDT, no necesariamente
las causantes. Un corte de alimentación puede impedir recuperar esa captura.

Para grabar una placa en modo BOOT:

```shell
idf.py -p COM3 flash
```

Adapta el puerto al asignado por el sistema. Las compilaciones posteriores
pueden instalarse desde **Ajustes → Actualización OTA**.

## Estructura

- `main/`: firmware, USB/Qx, servidor NUT, Wi-Fi, almacenamiento, LED y web.
- `platformio.ini`: entorno de compilación.
- `version.txt`: versión compartida por ESP-IDF, la web y NUT.
- `partitions.csv`: particiones factory, OTA y almacenamiento.
- `sdkconfig.defaults`: configuración base de ESP-IDF.

## Licencia

MIT. Copyright © 2026 Rafael Sanz.
