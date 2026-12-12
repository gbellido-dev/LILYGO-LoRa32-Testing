#include <Arduino.h>
#include <SD.h>
#include <SPI.h>
#include "config.h"
#include "display.h"

namespace {
constexpr uint32_t READ_MS = 5000;
constexpr uint32_t LOG_MS = 60000;
constexpr uint32_t SD_RETRY_MS = 10000;
constexpr uint16_t LOW_MV = 3500;
constexpr uint16_t MIN_START_MV = 3600;
constexpr uint16_t MAX_VALID_MV = 4500;

enum class State { Waiting, Recording, Finished, Error };
State state = State::Waiting;
SPIClass sdSpi(HSPI);
char logPath[16];
uint32_t startedAt = 0, lastRead = 0, lastLog = 0, lastSdAttempt = 0;
uint16_t millivolts = 0;

void fail(const char* message) {
  state = State::Error;
  Serial.printf("ERROR: %s\n", message);
  Display::show("ERROR", message, "Desconecta bateria", "y revisa por serie");
}

uint16_t measure() {
  uint32_t sum = 0;
  for (int i = 0; i < 16; ++i) sum += analogReadMilliVolts(BAT_PIN);
  return static_cast<uint16_t>(lroundf(sum / 16.0f * BAT_DIVIDER));
}

void showStatus() {
  char voltage[22], elapsed[22];
  snprintf(voltage, sizeof voltage, "Bateria: %.3f V", millivolts / 1000.0);
  snprintf(elapsed, sizeof elapsed, "Tiempo: %lu min",
           static_cast<unsigned long>((millis() - startedAt) / 60000));
  if (state == State::Recording)
    Display::show("TEST BATERIA", voltage, elapsed, "Vigila la bateria", "Parar a 3.50 V");
  else if (state == State::Finished)
    Display::show("TEST FINALIZADO", voltage, "DESCONECTA BATERIA", "Registro en microSD");
  else
    Display::show("ESPERANDO microSD", voltage, "Sin USB, con bateria", "NanoC6 desconectado");
}

bool appendLine(const char* line) {
  File file = SD.open(logPath, FILE_APPEND);
  if (!file) {
    fail("No se abre registro");
    return false;
  }
  size_t len = strlen(line);
  bool ok = file.write(reinterpret_cast<const uint8_t*>(line), len) == len;
  file.close();
  if (!ok) {
    fail("Error al guardar SD");
    return false;
  }
  return true;
}

bool logReading(const char* event) {
  char line[80];
  snprintf(line, sizeof line, "%lu,%u,%s\n",
           static_cast<unsigned long>((millis() - startedAt) / 1000),
           millivolts, event);
  if (!appendLine(line)) return false;
  Serial.print(line);
  return true;
}

void startTest() {
  millivolts = measure();
  if (millivolts < MIN_START_MV || millivolts > MAX_VALID_MV) {
    fail("Tension inicial invalida");
    return;
  }
  bool available = false;
  for (unsigned i = 0; i < 1000; ++i) {
    snprintf(logPath, sizeof logPath, "/BAT%03u.CSV", i);
    if (!SD.exists(logPath)) {
      available = true;
      break;
    }
  }
  if (!available) {
    fail("Sin nombres libres");
    return;
  }
  File file = SD.open(logPath, FILE_WRITE);
  if (!file) {
    fail("No se crea registro");
    return;
  }
  constexpr char header[] = "elapsed_s,battery_mv,event\n";
  bool ok = file.write(reinterpret_cast<const uint8_t*>(header), sizeof header - 1) == sizeof header - 1;
  file.close();
  if (!ok) {
    fail("Error en cabecera");
    return;
  }
  startedAt = lastRead = lastLog = millis();
  state = State::Recording;
  Serial.printf("Registro: %s\n", logPath);
  if (logReading("start")) showStatus();
}
}

void setup() {
  Serial.begin(115200);
  Display::begin();
  pinMode(LORA_CS, OUTPUT);
  digitalWrite(LORA_CS, HIGH);
  analogSetPinAttenuation(BAT_PIN, ADC_11db);
  sdSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  millivolts = measure();
  showStatus();
  Serial.println("Esperando microSD FAT; desconecta USB y NanoC6.");
  lastSdAttempt = millis() - SD_RETRY_MS;
}

void loop() {
  if (state == State::Error || state == State::Finished) {
    delay(100);
    return;
  }
  if (millis() - lastRead >= READ_MS) {
    lastRead = millis();
    millivolts = measure();
    if (millivolts > MAX_VALID_MV || millivolts < 2800) {
      fail("Lectura ADC invalida");
    } else if (millivolts <= LOW_MV) {
      if (state == State::Waiting || logReading("low")) {
        state = State::Finished;
        Serial.println("AVISO: desconecta la bateria manualmente.");
        showStatus();
      }
    } else if (state == State::Recording && millis() - lastLog >= LOG_MS) {
      lastLog = millis();
      if (logReading("sample")) showStatus();
    } else {
      showStatus();
    }
  }
  if (state == State::Waiting && millis() - lastSdAttempt >= SD_RETRY_MS) {
    lastSdAttempt = millis();
    if (SD.begin(SD_CS, sdSpi, 4000000, "/sd", 5, false) && SD.cardType() != CARD_NONE) {
      startTest();
    } else {
      SD.end();
      Serial.println("microSD no detectada o no legible; reintentando.");
    }
  }
  delay(10);
}
