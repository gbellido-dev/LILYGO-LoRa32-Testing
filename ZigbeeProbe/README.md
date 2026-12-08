# Prueba experimental de latencia Zigbee sobre LoRa

Esta prueba mide intercambios cifrados de ida y vuelta entre las dos LoRa32.
**No es todavía un túnel Zigbee:** no conecta el NanoC6, Zigbee2MQTT ni MQTT,
no transporta tramas ZBOSS y no prueba emparejamiento. Su propósito es medir
latencia y pérdidas antes de implementar el transporte real. No modifica la
configuración de Home Assistant ni la red Zigbee existente.

## Preparación

- Placas LoRa32 V2.1, antenas conectadas y alimentación en casa y garaje.
- La misma `LORA_KEY` real en `Bridge/include/secrets.h` al compilar ambos
  firmwares. La prueba reutiliza esa configuración y la radio de Bridge.
- Los parámetros de `Bridge/include/config.h` deben ser iguales en ambas
  placas. Por defecto: SF7, 125 kHz y 869.525 MHz. Verifica los requisitos
  regulatorios aplicables a tu ubicación.

Desde la raíz, compila y graba las placas por separado:

```powershell
pio run -e zigbee_probe_home -t upload
pio run -e zigbee_probe_garage -t upload
```

Grabar estos entornos **reemplaza temporalmente el firmware** de las placas.
Para restaurar el bridge, vuelve a grabar `bridge_home` y `bridge_garage`.
No ejecutes la prueba junto con otros nodos que compartan el mismo canal:
su tráfico puede interferir y contribuir al tiempo de ocupación.

## Ejecución

Abre el monitor serie de ambas placas a 115200 baudios. En casa, envía `s`.
Se ejecutan cinco intercambios por tamaño (16, 48 y 112 bytes de datos);
el garaje devuelve cada solicitud, incluida una referencia autenticada a
ella. Hay una sola solicitud pendiente y cada placa respeta el ciclo de
trabajo configurado. No se realizan reintentos.

Las líneas `RESULT` indican el tiempo desde que se encola la solicitud,
incluida la espera de radio, hasta recibir la respuesta completa. La
respuesta también incluye el nonce de la solicitud, por lo que su trama es
8 bytes mayor. `SUMMARY` muestra respuestas recibidas, fallos y los tiempos
mínimo, medio y máximo. `over_2s` cuenta respuestas de 2 segundos o más;
los fallos se cuentan por separado. Un `timeout` significa que no hubo una
respuesta válida en 10 segundos desde el final de la transmisión.

El umbral de 2 s sirve para comparar con el ACK serie de la implementación
ZBOSS de zigbee-herdsman consultada; **no equivale a una prueba de ese ACK**.
El tráfico real incluye más tramas, colisiones y tiempos de espera. Incluso
si todas las medidas están por debajo del umbral, Zigbee2MQTT podría fallar.
Envía el resultado de casa para decidir el siguiente experimento.

Las tramas se cifran y autentican con el mecanismo de Bridge. Como en Bridge,
no existe protección general contra replay: no uses esta prueba para transportar
credenciales ni datos Zigbee reales.
