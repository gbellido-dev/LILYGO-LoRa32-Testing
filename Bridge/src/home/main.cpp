// ---------------------------------------------------------------------------
//  Nodo CASA (Bridge): WiFi + MQTT.
//  Recibe por LoRa el estado de los sensores del garaje (cifrado con
//  AES-128-CCM), lo verifica, lo confirma (ACK autenticado) y lo publica en
//  MQTT con descubrimiento automático para Home Assistant.
//  Además mide el ruido del canal para detectar inhibidores (jamming).
// ---------------------------------------------------------------------------
#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include "config.h"
#include "protocol.h"
#include "radio.h"
#include "display.h"
#include "secure.h"

#if __has_include("secrets.h")
  #include "secrets.h"
#else
  #warning "Falta include/secrets.h: copia include/secrets.h.example"
  #include "secrets.h.example"
#endif

#ifndef HA_PREFIX
#define HA_PREFIX "homeassistant"   // prefijo de MQTT Discovery de Home Assistant
#endif

static WiFiClient   net;
static PubSubClient mqtt(net);
static String T(const char* sub) { return String(MQTT_PREFIX "/") + sub; }

static void publish(const char* sub, JsonDocument& doc, bool retain = false) {
  char out[400];
  size_t n = serializeJson(doc, out, sizeof out);
  Serial.printf("[%s] %s\n", sub, out);
  if (mqtt.connected()) mqtt.publish(T(sub).c_str(), (const uint8_t*)out, n, retain);
}

// ---------------- Puente garaje -> Home Assistant ----------------
struct Garage {
  bool     valid = false;
  bool     online = false;
  uint8_t  flags = 0;
  uint8_t  announced = 0;   // capacidades ya anunciadas a HA (SF_HAS_*)
  float    temp = NAN, hum = NAN, press = NAN;
  uint16_t events = 0, uptime = 0, batMv = 0;
  float    rssi = 0, snr = 0, rssiUp = 0;
  uint32_t lastRx = 0;
};
static Garage g;
#define CAPS (SF_HAS_PIR | SF_HAS_DOOR | SF_HAS_ENV | SF_HAS_BAT | SF_HAS_PWR)

// % aproximado de una LiPo según su tensión (curva típica en reposo)
static int batteryPct(uint16_t mv) {
  static const uint16_t v[] = {3300, 3500, 3600, 3700, 3750, 3800, 3870, 3950, 4050, 4200};
  static const uint8_t  p[] = {   0,    5,   10,   25,   35,   50,   60,   75,   90,  100};
  if (mv <= v[0]) return 0;
  for (int i = 1; i < 10; i++)
    if (mv <= v[i]) return p[i - 1] + (p[i] - p[i - 1]) * (mv - v[i - 1]) / (v[i] - v[i - 1]);
  return 100;
}

static void pubRaw(const String& topic, const char* payload, bool retain) {
  if (mqtt.connected()) mqtt.publish(topic.c_str(), payload, retain);
}

static void addDevice(JsonDocument& d, bool home);

static void haEntity(const char* comp, const char* obj, const char* name,
                     const char* devClass, const char* unit, const char* tpl,
                     bool diagnostic = false, const char* stateClass = "measurement") {
  JsonDocument d;
  d["name"] = name;
  d["unique_id"] = String("lora32_garage_") + obj;
  d["object_id"] = String("garaje_") + obj;
  d["state_topic"] = T("garage/state");
  d["value_template"] = tpl;
  if (devClass) d["device_class"] = devClass;
  if (!strcmp(comp, "sensor")) {
    if (unit) d["unit_of_measurement"] = unit;
    if (stateClass) d["state_class"] = stateClass;
  }
  if (diagnostic) d["entity_category"] = "diagnostic";
  // Disponible solo si el nodo de casa está conectado Y oye al garaje
  JsonArray av = d["availability"].to<JsonArray>();
  av.add<JsonObject>()["topic"] = T("status");
  av.add<JsonObject>()["topic"] = T("garage/availability");
  d["availability_mode"] = "all";
  addDevice(d, false);
  char out[1024];
  serializeJson(d, out, sizeof out);
  pubRaw(String(HA_PREFIX "/") + comp + "/lora32_garage/" + obj + "/config", out, true);
}

// ---------------- Nodo de casa: ruido y seguridad ----------------
static uint32_t rejected = 0;          // tramas con firma no válida
static float    noiseMin = 0;          // mínimo del periodo actual
static float    noiseFloor = NAN;      // último valor publicado
static uint32_t noisePeriodStart = 0, lastNoiseSample = 0;

static void addDevice(JsonDocument& d, bool home) {
  JsonObject dev = d["device"].to<JsonObject>();
  dev["identifiers"].to<JsonArray>().add(home ? "lora32_home" : "lora32_garage");
  dev["name"] = home ? "Puente LoRa (casa)" : "Garaje (LoRa)";
  dev["manufacturer"] = "LILYGO";
  dev["model"] = "LoRa32 SX1276";
  if (!home) dev["via_device"] = "lora32_home";
}

static void haHomeSensor(const char* obj, const char* name, const char* devClass,
                         const char* unit, const char* tpl, const char* stateClass,
                         bool diagnostic) {
  JsonDocument d;
  d["name"] = name;
  d["unique_id"] = String("lora32_home_") + obj;
  d["object_id"] = String("puente_lora_") + obj;
  d["state_topic"] = T("home/state");
  d["value_template"] = tpl;
  if (devClass) d["device_class"] = devClass;
  if (unit) d["unit_of_measurement"] = unit;
  d["state_class"] = stateClass;
  if (diagnostic) d["entity_category"] = "diagnostic";
  d["availability_topic"] = T("status");
  addDevice(d, true);
  char out[800];
  serializeJson(d, out, sizeof out);
  pubRaw(String(HA_PREFIX "/sensor/lora32_home/") + obj + "/config", out, true);
}

static void haAnnounceHome() {
  if (!mqtt.connected()) return;
  JsonDocument d;
  d["name"] = "Enlace LoRa";
  d["unique_id"] = "lora32_home_status";
  d["object_id"] = "puente_lora_status";
  d["state_topic"] = T("status");
  d["payload_on"] = "online";
  d["payload_off"] = "offline";
  d["device_class"] = "connectivity";
  d["entity_category"] = "diagnostic";
  addDevice(d, true);
  char out[600];
  serializeJson(d, out, sizeof out);
  pubRaw(HA_PREFIX "/binary_sensor/lora32_home/status/config", out, true);
  haHomeSensor("noise", "Ruido del canal", "signal_strength", "dBm",
               "{{ value_json.noise_dbm }}", "measurement", false);
  haHomeSensor("rejected", "Mensajes rechazados", nullptr, nullptr,
               "{{ value_json.rejected }}", "total_increasing", false);
}

static void publishHome() {
  JsonDocument d;
  if (!isnan(noiseFloor)) d["noise_dbm"] = roundf(noiseFloor);
  d["rejected"] = rejected;
  publish("home/state", d, true);
}

// Ruido de fondo: muestrea el RSSI del canal cada 500 ms y se queda con el
// MÍNIMO de cada minuto. Los paquetes legítimos no lo suben (son ráfagas);
// un inhibidor, que emite de forma continua, sí.
static void sampleNoise() {
  if (millis() - lastNoiseSample < 500) return;
  lastNoiseSample = millis();
  float r = Radio::channelRssi();
  if (!noisePeriodStart || r < noiseMin) noiseMin = r;
  if (!noisePeriodStart) noisePeriodStart = millis();
  if (millis() - noisePeriodStart >= 60000) {
    noiseFloor = noiseMin;
    noisePeriodStart = 0;
    publishHome();
  }
}

static void haAnnounce() {
  if (!mqtt.connected() || !g.valid) return;
  if (g.flags & SF_HAS_PIR)
    haEntity("binary_sensor", "motion", "Movimiento", "motion", nullptr,
             "{{ 'ON' if value_json.motion else 'OFF' }}");
  if (g.flags & SF_HAS_DOOR)
    haEntity("binary_sensor", "door", "Puerta", "door", nullptr,
             "{{ 'ON' if value_json.door_open else 'OFF' }}");
  if (g.flags & SF_HAS_ENV) {
    haEntity("sensor", "temperature", "Temperatura", "temperature", "°C",
             "{{ value_json.temperature }}");
    haEntity("sensor", "humidity", "Humedad", "humidity", "%",
             "{{ value_json.humidity }}");
    haEntity("sensor", "pressure", "Presión", "atmospheric_pressure", "hPa",
             "{{ value_json.pressure }}");
  }
  if (g.flags & SF_HAS_PIR)
    haEntity("sensor", "motion_events", "Activaciones PIR", nullptr, nullptr,
             "{{ value_json.motion_events }}", true, "total_increasing");
  haEntity("sensor", "rssi", "RSSI garaje→casa", "signal_strength", "dBm",
           "{{ value_json.rssi }}", true);
  haEntity("sensor", "snr", "SNR garaje→casa", "signal_strength", "dB",
           "{{ value_json.snr }}", true);
  haEntity("sensor", "rssi_up", "RSSI casa→garaje", "signal_strength", "dBm",
           "{{ value_json.rssi_up }}", true);
  haEntity("sensor", "uptime", "Tiempo encendido", "duration", "min",
           "{{ value_json.uptime_min }}", true, "total_increasing");
  if (g.flags & SF_HAS_BAT) {
    haEntity("sensor", "battery", "Batería", "battery", "%", "{{ value_json.battery }}");
    haEntity("sensor", "battery_voltage", "Tensión batería", "voltage", "V",
             "{{ value_json.battery_v }}", true);
  }
  if (g.flags & SF_HAS_PWR)
    haEntity("binary_sensor", "power", "Alimentación externa", "power", nullptr,
             "{{ 'ON' if value_json.external_power else 'OFF' }}");
  g.announced = g.flags & CAPS;
}

static void setGarageOnline(bool on) {
  g.online = on;
  pubRaw(T("garage/availability"), on ? "online" : "offline", true);
}

static void publishGarage() {
  JsonDocument d;
  if (g.flags & SF_HAS_PIR) d["motion"] = (bool)(g.flags & SF_MOTION);
  if (g.flags & SF_HAS_DOOR) d["door_open"] = (bool)(g.flags & SF_DOOR_OPEN);
  if (g.flags & SF_HAS_ENV) {
    d["temperature"] = roundf(g.temp * 10) / 10;
    d["humidity"] = roundf(g.hum);
    d["pressure"] = roundf(g.press * 10) / 10;
  }
  d["motion_events"] = g.events;
  d["rssi"] = roundf(g.rssi);
  d["snr"] = roundf(g.snr * 10) / 10;
  if (g.rssiUp) d["rssi_up"] = roundf(g.rssiUp);
  d["uptime_min"] = g.uptime;
  if (g.flags & SF_HAS_BAT) {
    d["battery"] = batteryPct(g.batMv);
    d["battery_v"] = roundf(g.batMv / 10.0f) / 100;
  }
  if (g.flags & SF_HAS_PWR) d["external_power"] = (bool)(g.flags & SF_EXT_POWER);
  publish("garage/state", d, true);
}

// Paquete de sensores del garaje: verificar, confirmar y publicar.
static void handleSensor(const uint8_t* buf, const RxInfo& rx, bool ack) {
  SensorData p;
  uint8_t nonce[SEC_NONCE_LEN];
  if (!Secure::open(buf, rx.len, sizeof(PktHdr), &p, sizeof p, nonce)) {
    // Alterado, falsificado o con otra clave: ni se confirma ni se publica.
    rejected++;
    Serial.printf("[home] trama RECHAZADA (firma no válida), RSSI %.0f\n", rx.rssi);
    publishHome();
    return;
  }
  // Si el ciclo de trabajo no nos deja contestar ya, no bloqueamos: se publica
  // igual y el garaje lo reenviará.
  if (ack && Radio::dutyWaitMs() < 100) {
    PktHdr h{PKT_MAGIC, PKT_SENS_ACK, buf[2]};
    uint8_t a[ACK_FRAME_LEN];
    size_t n = Secure::sealAck(&h, sizeof h, nonce, a, sizeof a);
    delay(30);
    if (n) Radio::send(a, n);
  }
  bool capsChanged = (p.flags & CAPS) != g.announced;
  g.valid = true;
  g.flags = p.flags;
  g.temp = p.temp100 / 100.0f;
  g.hum = p.hum10 / 10.0f;
  g.press = p.press10 / 10.0f;
  g.events = p.motionEvents;
  g.uptime = p.uptimeMin;
  g.batMv = p.batMv;
  g.rssiUp = p.ackRssi10 / 10.0f;
  g.rssi = rx.rssi;
  g.snr = rx.snr;
  g.lastRx = millis();
  if (capsChanged) haAnnounce();
  if (!g.online) setGarageOnline(true);
  publishGarage();
}

static void checkGarageTimeout() {
  if (g.online && millis() - g.lastRx > HEARTBEAT_S * 3000UL + 30000) setGarageOnline(false);
}

static void connectivity() {
  static uint32_t lastTry = 0;
  checkGarageTimeout();
  if (WiFi.status() != WL_CONNECTED) return;  // WiFi reconecta sola
  if (mqtt.connected()) { mqtt.loop(); return; }
  if (millis() - lastTry < 5000) return;
  lastTry = millis();
  String id = "lora32-bridge-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  bool ok = strlen(MQTT_USER)
      ? mqtt.connect(id.c_str(), MQTT_USER, MQTT_PASS, T("status").c_str(), 1, true, "offline")
      : mqtt.connect(id.c_str(), T("status").c_str(), 1, true, "offline");
  if (ok) {
    mqtt.publish(T("status").c_str(), "online", true);
    Serial.println("[mqtt] conectado");
    haAnnounceHome();
    publishHome();
    if (g.valid) { haAnnounce(); setGarageOnline(g.online); publishGarage(); }
  }
}

static void drawStatus() {
  char l0[24], l1[24], l2[24], l3[24], l4[24], l5[24];
  if (Secure::usingExampleKey()) snprintf(l0, sizeof l0, "CASA CLAVE EJEMPLO!");
  else snprintf(l0, sizeof l0, "CASA %s %s %s", WiFi.isConnected() ? "WiFi" : "----",
                mqtt.connected() ? "MQTT" : "----", rejected ? "!RECH" : "");
  const RadioParams& p = Radio::current();
  snprintf(l1, sizeof l1, "SF%u BW%.0f CR4/%u %ddBm", p.sf, p.bw, p.cr, p.power);
  if (!g.valid) {
    Display::show(l0, l1, "Garaje: sin datos");
    return;
  }
  snprintf(l2, sizeof l2, "Mov %s Puerta %s",
           !(g.flags & SF_HAS_PIR) ? "--" : (g.flags & SF_MOTION) ? "SI" : "no",
           !(g.flags & SF_HAS_DOOR) ? "--" : (g.flags & SF_DOOR_OPEN) ? "ABIER" : "cerr");
  if (g.flags & SF_HAS_ENV) snprintf(l3, sizeof l3, "%.1fC %.0f%% %.0fhPa", g.temp, g.hum, g.press);
  else snprintf(l3, sizeof l3, " ");
  snprintf(l4, sizeof l4, "%.0fdBm %.1fdB N%.0f", g.rssi, g.snr, noiseFloor);
  if (g.flags & SF_HAS_BAT)
    snprintf(l5, sizeof l5, "%s %lus %s%d%%", g.online ? "ok" : "PERDIDO",
             (unsigned long)((millis() - g.lastRx) / 1000),
             (g.flags & SF_EXT_POWER) ? "USB " : "BAT ", batteryPct(g.batMv));
  else
    snprintf(l5, sizeof l5, "%s hace %lus", g.online ? "garaje" : "PERDIDO",
             (unsigned long)((millis() - g.lastRx) / 1000));
  Display::show(l0, l1, l2, l3, l4, l5);
}

void setup() {
  Serial.begin(115200);
  pinMode(LED_PIN, OUTPUT);
  Display::begin();
  Display::show("CASA", "iniciando radio...");
  if (!Radio::begin()) {
    Display::show("CASA", "ERROR radio LoRa", "revisa placa/pines");
    while (true) delay(1000);
  }
  if (!Secure::begin()) {
    Display::show("CASA", "ERROR cifrado", "revisa LORA_KEY");
    while (true) delay(1000);
  }
  if (Secure::usingExampleKey())
    Serial.println("[home] AVISO: clave de ejemplo. Cambia LORA_KEY en secrets.h");
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(1024);
  Serial.println("[home] bridge listo");
  drawStatus();
}

void loop() {
  connectivity();
  uint8_t buf[64];
  RxInfo rx;
  if (Radio::poll(buf, sizeof buf, rx) && rx.len >= sizeof(PktHdr) && buf[0] == PKT_MAGIC &&
      buf[1] == PKT_SENSOR) {
    digitalWrite(LED_PIN, HIGH);
    handleSensor(buf, rx, true);
    digitalWrite(LED_PIN, LOW);
    drawStatus();
  }
  sampleNoise();
  static uint32_t lastDraw = 0;
  if (millis() - lastDraw > 2000) {
    lastDraw = millis();
    drawStatus();
  }
  delay(5);
}
