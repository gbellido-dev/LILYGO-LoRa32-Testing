#pragma once
#include <Arduino.h>

// Batería LiPo de la placa (GPIO35 con divisor x2 en la V2.1). Usa BAT_PIN,
// BAT_DIVIDER, POWER_SENSE_PIN y EXT_POWER_MV de config.h.
namespace Battery {
  void begin();
  void read();            // media de 16 lecturas + suavizado; llamar cada ~10 s
  bool present();         // hay lectura válida (BAT_PIN >= 0 y tensión plausible)
  bool powerKnown();      // se sabe si hay alimentación externa
  bool external();        // con USB/cargador
  uint16_t mv();          // tensión suavizada en mV (0 si no hay batería)
  int pct(uint16_t mv);   // % aproximado de una LiPo a partir de la tensión
}
