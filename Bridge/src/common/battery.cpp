#include "battery.h"
#include "config.h"

namespace {
float batMv = NAN;
bool extPower = false;
}

namespace Battery {

void begin() {
  if (POWER_SENSE_PIN >= 0) pinMode(POWER_SENSE_PIN, INPUT);
  if (BAT_PIN >= 0) analogSetPinAttenuation(BAT_PIN, ADC_11db);  // hasta ~3.1 V en el pin
  read();
}

bool present() { return BAT_PIN >= 0 && !isnan(batMv) && batMv > 2800 && batMv < 4500; }
bool powerKnown() { return present() || POWER_SENSE_PIN >= 0; }
bool external() { return extPower; }
uint16_t mv() { return present() ? (uint16_t)lroundf(batMv) : 0; }

void read() {
  if (BAT_PIN >= 0) {
    uint32_t sum = 0;
    for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(BAT_PIN);
    float v = sum / 16.0f * BAT_DIVIDER;
    batMv = isnan(batMv) ? v : batMv * 0.7f + v * 0.3f;
  }
  if (POWER_SENSE_PIN >= 0) {
    extPower = digitalRead(POWER_SENSE_PIN) == HIGH;
  } else if (present()) {
    // Con USB el cargador mantiene la celda a ~4.2 V; histéresis de 50 mV
    if (extPower && batMv < EXT_POWER_MV - 50) extPower = false;
    else if (!extPower && batMv >= EXT_POWER_MV) extPower = true;
  }
}

int pct(uint16_t mv) {
  static const uint16_t v[] = {3300, 3500, 3600, 3700, 3750, 3800, 3870, 3950, 4050, 4200};
  static const uint8_t  p[] = {   0,    5,   10,   25,   35,   50,   60,   75,   90,  100};
  if (mv <= v[0]) return 0;
  for (int i = 1; i < 10; i++)
    if (mv <= v[i]) return p[i - 1] + (p[i] - p[i - 1]) * (mv - v[i - 1]) / (v[i] - v[i - 1]);
  return 100;
}

}  // namespace Battery
