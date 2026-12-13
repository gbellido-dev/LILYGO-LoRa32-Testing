# Túnel experimental Zigbee sobre LoRa

```
Zigbee2MQTT (instancia de pruebas) -- TCP/WiFi --> LoRa32 casa
  <-- LoRa cifrado --> LoRa32 garaje -- UART --> NanoC6 <-- Zigbee --> sensores
```

El túnel transporta bytes ZBOSS; no es una integración MQTT propia. Separa los
datos en fragmentos de 32 bytes, retransmite solicitudes perdidas y cierra TCP
si no puede entregar los datos. Mantiene una sola conexión TCP. Se usan
sesiones con desafío aleatorio, secuencia y respuestas autenticadas para no
aceptar respuestas antiguas como actuales.

**Es experimental.** Se ha probado con Zigbee2MQTT y dos sensores reales,
pero se han observado reintentos y timeouts; no se ha validado su fiabilidad
prolongada ni en las ubicaciones definitivas. No lo uses para alarmas ni para
sustituir tu red existente. Un corte de alimentación o un desbordamiento UART
interrumpe el flujo y puede requerir reconectar o reiniciar el coordinador.
La UART no tiene control de flujo: ráfagas prolongadas pueden saturar sus buffers.

## Seguridad y configuración

- Configura Wi-Fi y una `LORA_KEY` propia en `Bridge/include/secrets.h`;
  ambos LoRa32 deben usar la misma clave. El firmware no arranca con la clave
  de ejemplo.
- **Por defecto no hay filtro de IP:** cualquier equipo con acceso al puerto
  TCP 6638 puede conectarse al coordinador. TCP no tiene autenticación ni
  cifrado y el flujo puede contener claves Zigbee. Úsalo solo en una LAN
  aislada y de confianza; no expongas el puerto a Internet, redes públicas ni
  VPN no confiables.
- Para activar opcionalmente el filtro, añade `-DTUNNEL_RESTRICT_IP=1` a los
  `build_flags` de `zigbee_tunnel_home`, copia
  `ZigbeeTunnel/include/secrets.h.example` como `secrets.h` en esa carpeta y
  establece `TUNNEL_ALLOWED_IP` a la IP de origen de Zigbee2MQTT, fija o
  reservada. Un archivo `secrets.h` existente no activa el filtro por sí solo.
  La IP permitida no impide suplantación ni escuchas. Recompila y graba casa
  para aplicar cualquier cambio.
- El cifrado LoRa usa AES-CCM y la configuración de radio de Bridge. La prueba
  anterior se hizo con SF7; verifica requisitos regulatorios locales y el
  rendimiento en las ubicaciones definitivas.

## Cableado

Con ambas placas desconectadas de alimentación:

| NanoC6 | LoRa32 V2.1 del garaje |
|--------|------------------------|
| GPIO2 / amarillo / TX | GPIO13 / RX |
| GPIO1 / blanco / RX | GPIO14 / TX |
| GND / negro | GND |

UART: 115200 baudios, 8N1, sin control de flujo. Las señales son de 3,3 V.
El cable rojo del NanoC6 es **5 V**: déjalo sin conectar si alimentas cada
placa por su propio USB. No unas las alimentaciones sin comprobar el esquema.
Pon antenas a las dos LoRa32 antes de encenderlas. Los pines son para la
V2.1/T3 V1.6.x, no para la V1.0.
Retira la tarjeta microSD: GPIO13 y GPIO14 están conectados a su ranura.
No uses GPIO16 ni GPIO17: en el ESP32-PICO-D4 están conectados a la flash.
Consulta el [esquema de la T3 V1.6.1](https://github.com/Xinyuan-LilyGO/LilyGo-LoRa-Series/blob/master/schematic/T3_V1.6.1.pdf)
y confirma la versión de la placa antes de soldar.

## Estado de las pruebas

- El coordinador respondió a cuatro pruebas ZBOSS por USB, no por UART.
- Una versión de prueba con eco en el garaje devolvió 260 bytes binarios
  intactos. Una interrupción durante otra transferencia cerró TCP.
- La versión final arrancó en ambas LoRa32, estableció una sesión LoRa y
  rechazó una conexión TCP desde una IP no autorizada. En 35 segundos sin
  cliente no hubo cierres ni errores, pero se observaron dos reintentos.
- Con el NanoC6 cableado a la LoRa del garaje, una petición real ZBOSS
  `GET_MODULE_VERSION` atravesó TCP, LoRa y UART y recibió ACK y respuesta
  con CRC válido. El ACK tardó 1,94 s y la respuesta 3,34 s en esta prueba.
  Las placas estaban juntas; esto no prueba su rendimiento en las ubicaciones
  definitivas ni la compatibilidad completa con Zigbee2MQTT.
- Con la imagen experimental, Zigbee2MQTT completó la entrevista de un
  SNZB-02P y un SNZB-04, y Home Assistant recibió sus estados. Se observaron
  timeouts y reintentos; faltan pruebas de continuidad y distancia.

  ## Imagen experimental de Zigbee2MQTT

  En `zigbee2mqtt-experimental` hay una imagen basada en Zigbee2MQTT 2.14.4
  que amplía de 2 a 60 segundos la espera del ACK ZBOSS. El parche exige la
  versión exacta 11.3.0 de zigbee-herdsman y falla al compilar si el código no
  coincide. También elimina las tramas completas de dos mensajes de error;
  el registro en modo debug puede seguir mostrando datos sensibles.

  Para compilarla en Portainer, selecciona **Images → Build a new image → Web
  editor**, asigna el nombre `zigbee2mqtt-lora:2.14.4`, pega el contenido del
  `Dockerfile` y añade `patch-zboss.cjs` con **Select files**. Comprueba que la
  compilación termine correctamente.

  En el stack existente, cambia solo la imagen de Zigbee2MQTT a
  `zigbee2mqtt-lora:2.14.4` y conserva sus volúmenes, redes, puertos y variables.
  Desactiva la opción de descargar una imagen nueva si Portainer la ofrece:
  la imagen creada es local. Antes de actualizar, revisa qué servicios
  recreará Portainer. Para volver atrás, restaura la imagen anterior sin borrar
  el directorio de datos.

  La imagen arrancó, publicó estado MQTT `online` y reconoció los dos sensores.
  Aumentar el tiempo del ACK no garantiza que otros límites del protocolo sean
  suficientes. La clave de la primera red apareció en registros compartidos;
  se recreó la red vacía con otra configuración. Los registros y la copia
  anterior contienen información sensible y deben mantenerse privados.

## Firmware LoRa32

Desde la raíz, compila y graba las placas por separado:

```powershell
pio run -e zigbee_tunnel_home -t upload --upload-port COM11
pio run -e zigbee_tunnel_garage -t upload --upload-port COM10
```

Los puertos indicados corresponden a la conexión actual y pueden cambiar;
identifica la placa antes de grabar. Esto reemplaza el firmware anterior.
Para restaurar Bridge, graba
`bridge_home` y `bridge_garage`. El monitor serie funciona a 115200 baudios y
muestra la IP del nodo de casa, el estado del enlace y errores.

### Pantallas

Cada pantalla indica `CASA` o `GARAJE`, el estado `ENLAZADO`/`SIN ENLACE` y
el RSSI en dBm de la última trama LoRa válida recibida desde el otro nodo.
Un valor menos negativo representa una señal recibida más fuerte. El RSSI no
es la potencia de transmisión ni mide la señal Zigbee de los sensores.
El estado indica recepción autenticada reciente en una sesión activa; caduca
tras 30 segundos sin recepción válida o antes si termina la sesión. No prueba
que UART, Zigbee2MQTT o los sensores estén funcionando. La pantalla se
actualiza periódicamente y no genera tráfico LoRa adicional. `TX` y `RX` en
la esquina superior muestran durante 1,5 segundos el envío y la recepción
LoRa de tramas con datos ZBOSS, respectivamente. Se muestran desde el punto de
vista de cada placa e incluyen reintentos; no indican entrega confirmada ni
funcionamiento de los sensores. Las tramas de control vacías no los activan.

![Pantallas con batería](pantallas.png)

La línea grande central muestra la batería del **garaje**, leída en GPIO35
(divisor ×2 de la V2.1) cada 10 segundos:

- En el garaje: su propia batería, p. ej. `87% BAT` o `100% USB`.
- En casa: `GAR 87% BAT`. El dato viaja dentro de cada respuesta LoRa
  (2 bytes de tensión y 1 de alimentación, sin tramas extra), así que solo
  se actualiza mientras hay sesión. Si no llega nada en 30 segundos, pasa a
  `GAR --%`. Si el garaje no tiene batería, muestra `GAR sin bat.`.

`USB`/`BAT` indica si hay alimentación externa. Se deduce de la tensión: con
USB, el cargador mantiene la celda por encima de 4,15 V. El porcentaje sigue
la curva aproximada de una LiPo y oscila con la carga. Este cambio sube la
versión del protocolo del túnel, así que hay que grabar **las dos**
placas: con versiones distintas, cada una descarta las tramas de la otra.

### SF automático

Las placas ajustan solas el SF dentro de SF7–SF10 (por defecto). Arrancan en
`LINK_SF` y la pantalla muestra el SF actual junto al RSSI.

Casa decide y el garaje obedece:

1. En cada intercambio, casa calcula el **margen**: el peor SNR de los dos
   sentidos menos el mínimo que necesita ese SF (SF7 −7,5 dB, SF8 −10,
   SF9 −12,5, SF10 −15). El garaje devuelve en cada respuesta el SNR con que
   oyó a casa.
2. **Bajar** (más lento, más alcance): si el margen medio baja de 3 dB, o si
   hay reintentos frecuentes y el margen no es holgado. Con margen sobrado,
   las pérdidas son interferencias y un SF más lento no las arregla.
3. **Subir** (más rápido): tras 10 intercambios seguidos sin reintentos y
   con un margen previsto de al menos 8 dB en el SF siguiente. Después de
   bajar, subir queda bloqueado 1 min, y el bloqueo se duplica (hasta 16 min)
   si oscila.
4. El cambio viaja dentro de una solicitud cifrada. El garaje responde en el
   SF actual y cambia; casa cambia al recibir la respuesta. Si casa no habla
   en el SF nuevo, el garaje vuelve al anterior. Si el SF nuevo no funciona,
   casa también vuelve.
5. Si el enlace se pierde, los dos pasan a SF10 y vuelven a subir solos.

Velocidad aproximada con tramas llenas (32 bytes por sentido) y el 10 % de
ciclo de trabajo:

| SF | Ciclo | Por sentido |
|----|-------|-------------|
| 7 | 1,9 s | 17 B/s |
| 8 | 3,3 s | 9,6 B/s |
| 9 | 5,9 s | 5,4 B/s |
| 10 | 10,8 s | 3,0 B/s |

Por encima de SF9 es probable que Zigbee2MQTT agote sus tiempos de espera;
SF10 sirve sobre todo para no perder el enlace. Se configura en
`platformio.ini` con `build_flags`:

- `-DTUNNEL_SF_MAX=9` limita el SF más lento.
- `-DTUNNEL_SF_MIN=8` limita el más rápido.
- `-DTUNNEL_ADAPTIVE_SF=0` fija el SF en `LINK_SF`.

El monitor serie muestra cada decisión con líneas `[sf]`.

La lógica se ha probado en un simulador en PC, con las dos placas, señal
variable y pérdidas aleatorias. No se ha probado en radio real. Esta versión
cambia el protocolo a la versión 3: graba **las dos** placas.

En una instancia Zigbee2MQTT **independiente**, sin modificar la ya existente,
la configuración experimental del coordinador es:

```yaml
serial:
  adapter: zboss
  port: tcp://IP_DEL_LORA_CASA:6638
```

Usa el broker MQTT existente, pero un `base_topic` y un directorio de datos
distintos para la instancia de pruebas. No emparejes dispositivos de la red
actual hasta aceptar que tendrán que salir de ella. Si se activa el filtro IP,
el acceso TCP puede rechazarse si Zigbee2MQTT sale a la red con una IP distinta
de la indicada; comprueba el monitor serie y ajusta `TUNNEL_ALLOWED_IP`.

## Coordinador NanoC6

El NanoC6 utiliza el firmware ZBOSS NCP
[esp-coordinator v1.5.82](https://github.com/tostmann/esp-coordinator/tree/v1.5.82).
La configuración adicional en `sdkconfig.nanoc6` adapta la UART al conector
HY2.0-4P de la placa:

| NanoC6 | Función | Color del conector |
|--------|---------|--------------------|
| GPIO2 | TX hacia el receptor del LoRa32 | Amarillo |
| GPIO1 | RX desde el transmisor del LoRa32 | Blanco |
| GND | Tierra común | Negro |

UART: 115200 baudios, 8N1, sin control de flujo. Las señales son de 3,3 V;
el cable rojo del conector es **5 V**, no una señal UART de 3,3 V. No conectes
alimentaciones entre placas sin comprobar previamente el esquema.

## Compilación del coordinador

Con ESP-IDF 5.5.3 instalado y su entorno activado, desde la raíz del proyecto:

```powershell
git clone --branch v1.5.82 --depth 1 https://github.com/tostmann/esp-coordinator.git .pio\esp-coordinator
Set-Location .pio\esp-coordinator
idf.py -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;..\..\ZigbeeTunnel\sdkconfig.nanoc6" set-target esp32c6 build
idf.py -p COM13 flash
```

`set-target` limpia la compilación anterior del proyecto de coordinador. La
grabación sustituye el firmware del NanoC6; comprueba el puerto antes de
ejecutarla. Para reproducir la configuración desde cero usa un directorio de
coordinador nuevo, sin un `sdkconfig` anterior.

La respuesta a comandos ZBOSS se puede comprobar por USB con
`python test\dup_drop_check.py COM13`, desde el directorio del coordinador.
Esto no verifica la UART física ni la comunicación Zigbee o LoRa.
