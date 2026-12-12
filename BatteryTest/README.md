# Registro experimental de tensión de batería

Proyecto independiente para LoRa32 V2.1: mide GPIO35 y guarda tensión y tiempo
en una microSD FAT32. No usa Wi-Fi ni LoRa. El firmware **sustituye el túnel**
durante la prueba; el consumo no representa necesariamente el uso habitual.

## Seguridad y montaje

- Solo para LiPo/Li-ion de una celda de 3,7 V nominales y 4,2 V máximos,
  con protección adecuada, bajo supervisión. No dejar cargando ni descargando
  sin vigilancia. Ante hinchazón, calor anormal o daños, interrumpe la prueba.
- **Desconecta completamente el NanoC6 antes de poner la tarjeta**: la UART
  comparte GPIO13 y GPIO14 con la ranura microSD. Vuelve a conectarlo solo
  después de apagar la placa y retirar la tarjeta.
- El aviso de 3,50 V es orientativo: el ADC puede ser inexacto y la carga
  provoca caídas de tensión. Contrasta la medida con un multímetro; detén la
  prueba antes si la tensión real alcanza ese valor.
- **El firmware no desconecta la batería.** Cuando aparece
  `DESCONECTA BATERIA`, desconéctala manualmente. La electrónica sigue
  consumiendo hasta entonces; la protección no sustituye la supervisión.
- El USB alimenta y carga la batería. No lo uses durante la descarga. El
  firmware **no puede detectar de forma fiable si el USB está conectado**.

## Uso

1. Compila `pio run -e battery_test` y graba solo la LoRa del garaje tras
   identificar el puerto. Esto interrumpe Zigbee2MQTT; no graba el NanoC6.
2. Carga la batería y comprueba su tensión con un multímetro. Desconecta USB y
   batería; desconecta completamente el NanoC6 mediante su conector.
3. Inserta una microSD FAT32 preparada con antelación. El firmware no la
   formatea. Conecta solo la batería: al detectar la tarjeta inicia el
   registro automáticamente. Espera `TEST BATERIA` y `Tiempo: 0 min`.
   Si no detecta la tarjeta, lo indica por serie y reintenta cada 10 segundos.
4. Supervisa periódicamente la tensión. Al llegar al aviso, desconecta la
   batería manualmente. No descargues hasta que la placa se apague.
5. Con la placa apagada, retira la microSD y lee el archivo `BAT000.CSV` (o
   el siguiente número libre) en un ordenador. No se sobrescriben registros.
6. Retira la tarjeta antes de reconectar el NanoC6. Graba
   `zigbee_tunnel_garage` para volver al túnel y comprueba el enlace.

Se guarda una muestra inicial, una por minuto y una al alcanzar el umbral:
`elapsed_s,battery_mv,event`. Cada línea se cierra tras escribirse. No retires
la tarjeta con la placa encendida. Un reinicio inicia otro archivo, sin
reanudar el anterior; un corte durante la escritura puede perder datos.
Los fallos de lectura o escritura se muestran en pantalla y por serie.

La curva describe tensión frente a tiempo con este montaje, temperatura y
carga. No mide corriente ni capacidad en mAh, y sus extremos no equivalen a
un porcentaje universal o exacto. El valor durante la carga puede diferir del
valor después de desconectar el cargador.
