#include <Arduino.h>
#include <string.h>
#include "config.h"
#include "display.h"
#include "radio.h"
#include "secure.h"
#include "battery.h"
#include <esp_system.h>

#if TUNNEL_HOME
#include <WiFi.h>
#include "secrets.h"
#ifndef TUNNEL_RESTRICT_IP
#define TUNNEL_RESTRICT_IP 0
#endif
#if TUNNEL_RESTRICT_IP != 0 && TUNNEL_RESTRICT_IP != 1
#error "TUNNEL_RESTRICT_IP debe ser 0 o 1"
#endif
#if TUNNEL_RESTRICT_IP
#if !__has_include("../include/secrets.h")
#error "Copia ZigbeeTunnel/include/secrets.h.example como secrets.h"
#endif
#include "../include/secrets.h"
#ifndef TUNNEL_ALLOWED_IP
#error "Define TUNNEL_ALLOWED_IP en ZigbeeTunnel/include/secrets.h"
#endif
#endif
#else
#include <driver/uart.h>
#endif

#ifndef TUNNEL_HOME
#error "TUNNEL_HOME must be defined"
#endif

// SF automático: casa mide el margen de señal en los dos sentidos y propone
// subir o bajar un escalón. Rango configurable con build_flags.
#ifndef TUNNEL_ADAPTIVE_SF
#define TUNNEL_ADAPTIVE_SF 1
#endif
#ifndef TUNNEL_SF_MIN
#define TUNNEL_SF_MIN 7
#endif
#ifndef TUNNEL_SF_MAX
#define TUNNEL_SF_MAX 10
#endif
#if TUNNEL_SF_MIN < 7 || TUNNEL_SF_MAX > 12 || TUNNEL_SF_MIN > TUNNEL_SF_MAX
#error "Rango TUNNEL_SF_MIN..TUNNEL_SF_MAX no valido (7..12)"
#endif

namespace {
constexpr uint8_t MAGIC = 0xD7;
constexpr uint8_t VERSION = 3;  // v3: batería y SF automático
constexpr size_t CHUNK = 32;
constexpr size_t FRAME_MAX = 128;
constexpr uint8_t MAX_ATTEMPTS = 5;
constexpr uint32_t SESSION_IDLE_MIN_MS = 15000;
constexpr uint32_t POLL_IDLE_MS = 1000;
constexpr uint32_t TURNAROUND_MS = 50;
constexpr uint32_t LINK_FRESH_MS = 30000;
constexpr uint32_t DISPLAY_REFRESH_MS = 2000;
constexpr uint32_t ACTIVITY_MS = 1500;
constexpr uint32_t BATTERY_READ_MS = 10000;
constexpr uint8_t PWR_KNOWN = 0x01, PWR_EXTERNAL = 0x02;

// SF: rango, escalón seguro al perder el enlace y criterios de cambio
constexpr uint8_t SF_MIN = TUNNEL_SF_MIN, SF_MAX = TUNNEL_SF_MAX;
constexpr uint8_t SF_SAFE = SF_MAX;
constexpr uint8_t SF_START = LINK_SF < SF_MIN ? SF_MIN : LINK_SF > SF_MAX ? SF_MAX : LINK_SF;
constexpr float UP_MARGIN_DB = 8;     // margen previsto en el SF rápido para subir
constexpr float DOWN_MARGIN_DB = 3;   // margen medio por debajo del cual se baja
constexpr uint8_t UP_COUNT = 10;      // intercambios limpios seguidos antes de subir
constexpr uint32_t UP_BACKOFF_MS = 60000, UP_BACKOFF_MAX_MS = 960000;
constexpr uint32_t STABLE_RESET_MS = 600000;
constexpr uint32_t LOST_MIN_MS = 20000;

enum Type : uint8_t { HELLO = 1, WELCOME = 2, REQUEST = 3, RESPONSE = 4 };

struct __attribute__((packed)) Hello {
  uint8_t session[8];
};
struct __attribute__((packed)) Welcome {
  uint8_t session[8];
  uint8_t helloNonce[SEC_NONCE_LEN];
  uint8_t challenge[8];
};
struct __attribute__((packed)) Request {
  uint8_t session[8];
  uint8_t challenge[8];
  uint32_t id;
  uint8_t nextSf;  // SF propuesto para después de esta respuesta (0 = igual)
  uint8_t size;
  uint8_t data[CHUNK];
};
struct __attribute__((packed)) Response {
  uint8_t session[8];
  uint8_t challenge[8];
  uint8_t requestNonce[SEC_NONCE_LEN];
  uint32_t id;
  uint8_t status;
  uint16_t batMv;  // batería del garaje en mV (0 = sin batería)
  uint8_t power;   // PWR_KNOWN | PWR_EXTERNAL
  int8_t snrQ;     // SNR con que el garaje oyó la solicitud, en 1/4 dB
  uint8_t sfAfter; // SF que usará el garaje tras enviar esta respuesta
  uint8_t size;
  uint8_t data[CHUNK];
};
constexpr size_t REQ_PREFIX = offsetof(Request, data);
constexpr size_t RESP_PREFIX = offsetof(Response, data);
constexpr size_t HEADER = 3;
static_assert(HEADER + SEC_OVERHEAD + sizeof(Response) <= FRAME_MAX, "frame too large");
constexpr size_t REQ_FRAME_MAX = HEADER + SEC_OVERHEAD + sizeof(Request);
constexpr size_t RESP_FRAME_MAX = HEADER + SEC_OVERHEAD + sizeof(Response);

uint8_t rxFrame[FRAME_MAX], txFrame[FRAME_MAX], rxPlain[sizeof(Response)];
uint8_t txNonce[SEC_NONCE_LEN], rxNonce[SEC_NONCE_LEN];
bool linkHeard = false;
uint32_t lastLinkRx = 0, lastDisplay = 0;
uint32_t lastTxData = 0, lastRxData = 0;
bool txSeen = false, rxSeen = false, displayedTx = false, displayedRx = false;
float linkRssi = 0;
// Batería del garaje tal como se ve en este nodo (en casa, la recibida)
uint16_t garBatMv = 0;
uint8_t garPower = 0;
bool garBatKnown = false;
uint32_t garBatAt = 0, lastBatRead = 0;

uint8_t curSf = LINK_SF;  // Radio::begin() arranca en LINK_SF

// SNR mínimo demodulable del SX1276 para cada SF
float snrLimit(uint8_t sf) { return -7.5f - 2.5f * (sf - 7); }

// Tiempo en el aire (fórmula de Semtech) para un SF cualquiera, en ms
uint32_t airtimeAt(uint8_t sf, size_t len) {
  float tsym = (float)(1UL << sf) / (float)LINK_BW;
  int de = tsym > 16.0f ? 1 : 0;  // LowDataRateOptimize, como RadioLib
  int num = 8 * (int)len - 4 * sf + 28 + 16;
  int den = 4 * (sf - 2 * de);
  int nPay = 8 + (num > 0 ? (num + den - 1) / den : 0) * LINK_CR;
  return (uint32_t)ceilf((LORA_PREAMBLE + 4.25f + nPay) * tsym);
}

// Espera obligatoria tras transmitir una trama (ciclo de trabajo)
uint32_t offTimeMs(uint8_t sf, size_t len) {
  return (uint32_t)(airtimeAt(sf, len) * (1.0f / DUTY_CYCLE - 1.0f)) + 50;
}

// Tiempo hasta dar una solicitud por perdida y repetirla
uint32_t retryMs(uint8_t sf) {
  uint32_t exchange = airtimeAt(sf, REQ_FRAME_MAX) + TURNAROUND_MS +
                      airtimeAt(sf, RESP_FRAME_MAX) + 500;
  uint32_t duty = offTimeMs(sf, REQ_FRAME_MAX);
  return exchange > duty ? exchange : duty;
}

// Cuánto espera el garaje en el SF nuevo antes de volver al anterior si casa
// no confirma el cambio. Casa abandona antes (2 intentos), así que siempre
// acaban coincidiendo en el SF anterior.
uint32_t probationMs(uint8_t oldSf, uint8_t newSf) {
  return offTimeMs(oldSf, RESP_FRAME_MAX) + 2 * offTimeMs(newSf, RESP_FRAME_MAX) +
         4 * retryMs(newSf) + 1000;
}

uint32_t sessionIdleMs() {
  uint32_t t = 4 * retryMs(curSf) + offTimeMs(curSf, RESP_FRAME_MAX);
  return t > SESSION_IDLE_MIN_MS ? t : SESSION_IDLE_MIN_MS;
}

void setSf(uint8_t sf, const char* why) {
  if (sf == curSf) return;
  if (!Radio::apply({sf, (float)LINK_BW, LINK_CR, LINK_POWER})) return;
  Serial.printf("[sf] SF%u -> SF%u (%s)\n", curSf, sf, why);
  curSf = sf;
}

void recordLink(const RxInfo& rx) {
  linkHeard = true;
  lastLinkRx = millis();
  linkRssi = rx.rssi;
}

void recordTxData() {
  txSeen = true;
  lastTxData = millis();
}

void recordRxData() {
  rxSeen = true;
  lastRxData = millis();
}

void showLink(bool sessionActive) {
  bool linked = sessionActive && linkHeard && millis() - lastLinkRx < LINK_FRESH_MS;
  char signal[24];
  if (linked) snprintf(signal, sizeof signal, "SF%u  RSSI %.0f dBm", curSf, linkRssi);
  else snprintf(signal, sizeof signal, "SF%u  RSSI -- dBm", curSf);
  char power[24];
  const char* line = power;
#if TUNNEL_HOME
  // Dato del garaje; caduca como el enlace
  bool fresh = garBatKnown && millis() - garBatAt < LINK_FRESH_MS;
  const char* who = "GAR ";
#else
  garBatMv = Battery::mv();
  garPower = Battery::powerKnown() ? PWR_KNOWN | (Battery::external() ? PWR_EXTERNAL : 0) : 0;
  bool fresh = true;
  const char* who = "";
#endif
  const char* pw = !(garPower & PWR_KNOWN) ? "" : (garPower & PWR_EXTERNAL) ? " USB" : " BAT";
  if (!(garBatMv || (garPower & PWR_KNOWN))) {
#if TUNNEL_HOME
    line = garBatKnown ? "GAR sin bat." : nullptr;
#else
    line = nullptr;  // placa sin lectura de batería: diseño de siempre
#endif
  } else if (!fresh) {
    snprintf(power, sizeof power, "%s--%%", who);
  } else if (garBatMv) {
    snprintf(power, sizeof power, "%s%d%%%s", who, Battery::pct(garBatMv), pw);
  } else {
    snprintf(power, sizeof power, "%s%s", who, pw + 1);
  }
#if TUNNEL_HOME
  Display::showLink("CASA", linked, signal, line, displayedTx, displayedRx);
#else
  Display::showLink("GARAJE", linked, signal, line, displayedTx, displayedRx);
#endif
}

bool seal(uint8_t type, const void* data, size_t len, uint8_t* out,
          size_t& outLen, uint8_t nonce[SEC_NONCE_LEN]) {
  const uint8_t header[HEADER] = {MAGIC, VERSION, type};
  outLen = Secure::seal(header, sizeof header, data, len, out, FRAME_MAX, nonce);
  if (!outLen) Serial.println("[tunnel] error cifrando trama");
  return outLen != 0;
}

bool open(const RxInfo& rx, uint8_t& type, size_t& plainLen) {
  if (rx.len < HEADER + SEC_OVERHEAD || rxFrame[0] != MAGIC ||
      rxFrame[1] != VERSION) return false;
  plainLen = rx.len - HEADER - SEC_OVERHEAD;
  if (plainLen > sizeof rxPlain) {
    Serial.println("[tunnel] trama demasiado larga");
    return false;
  }
  if (!Secure::open(rxFrame, rx.len, HEADER, rxPlain, plainLen, rxNonce)) {
    Serial.println("[tunnel] trama no autenticada");
    return false;
  }
  type = rxFrame[2];
  return true;
}

#if TUNNEL_HOME
constexpr uint16_t TCP_PORT = 6638;
WiFiServer server(TCP_PORT);
WiFiClient client;
bool clientActive = false;
#if TUNNEL_RESTRICT_IP
IPAddress allowedIp;
#endif
enum class State { HelloQueued, HelloWait, Ready, RequestWait };
State state = State::HelloQueued;
uint8_t session[8], challenge[8], requestNonce[SEC_NONCE_LEN];
uint32_t requestId = 0, sentAt = 0, lastPoll = 0, nextReqAt = 0;
uint8_t attempts = 0;
size_t txLen = 0;
bool serverStarted = false;
bool txHasData = false;

// --- SF automático (casa decide; el garaje obedece) ---
uint8_t prevSf = 0;            // SF anterior durante el periodo de prueba
bool probation = false;        // primer intercambio en el SF nuevo aún sin completar
uint32_t probationId = 0;      // id de ese primer intercambio
uint32_t holdUntil = 0;        // no cerrar la conexión antes (el garaje vuelve)
uint8_t inflightSf = 0;        // SF propuesto en la solicitud en vuelo
uint8_t goodRun = 0;           // intercambios seguidos sin reintentos
uint8_t samples = 0;
float recent[UP_COUNT];        // márgenes de los últimos intercambios limpios
uint8_t recentIdx = 0;
float marginAvg = 0;
uint8_t retryHist = 0;         // 1 bit por intercambio: ¿necesitó reintentos?
uint32_t upBlockedUntil = 0, upBackoff = UP_BACKOFF_MS, lastSwitchAt = 0;
float lastMargin = NAN;

void resetQuality() {
  goodRun = 0;
  samples = 0;
  marginAvg = 0;
  retryHist = 0;
}

// Peor margen de los últimos UP_COUNT intercambios limpios
float recentMin() {
  uint8_t n = goodRun < UP_COUNT ? goodRun : UP_COUNT;
  float m = 99;
  for (uint8_t i = 1; i <= n; i++) {
    float v = recent[(recentIdx + UP_COUNT - i) % UP_COUNT];
    if (v < m) m = v;
  }
  return m;
}

void blockUp() {
  upBlockedUntil = millis() + upBackoff;
  Serial.printf("[sf] subir bloqueado %lus\n", (unsigned long)(upBackoff / 1000));
  upBackoff = upBackoff * 2 > UP_BACKOFF_MAX_MS ? UP_BACKOFF_MAX_MS : upBackoff * 2;
}

void recordQuality(float margin, uint8_t used) {
  lastMargin = margin;
  bool retried = used > 1;
  retryHist = (uint8_t)(retryHist << 1) | (retried ? 1 : 0);
  marginAvg = samples ? marginAvg * 0.75f + margin * 0.25f : margin;
  if (samples < 255) samples++;
  if (retried) {
    goodRun = 0;
  } else {
    recent[recentIdx] = margin;
    recentIdx = (recentIdx + 1) % UP_COUNT;
    if (goodRun < 255) goodRun++;
  }
}

// SF que proponer en la próxima solicitud (0 = mantener)
uint8_t decideSf() {
#if TUNNEL_ADAPTIVE_SF
  if (probation) return 0;
  if (millis() - lastSwitchAt > STABLE_RESET_MS) upBackoff = UP_BACKOFF_MS;
  // Bajar si falta margen, o si hay reintentos frecuentes y el margen no es
  // holgado (con margen sobrado las pérdidas son interferencias y un SF más
  // lento, con más tiempo en el aire, no las arregla).
  if (curSf < SF_MAX && samples >= 3 &&
      (marginAvg < DOWN_MARGIN_DB ||
       (__builtin_popcount(retryHist) >= 3 && marginAvg < UP_MARGIN_DB + 2.5f)))
    return curSf + 1;
  if (curSf > SF_MIN && goodRun >= UP_COUNT &&
      recentMin() - 2.5f >= UP_MARGIN_DB && (int32_t)(millis() - upBlockedUntil) >= 0)
    return curSf - 1;
#endif
  return 0;
}

void newSession() {
  esp_fill_random(session, sizeof session);
  memset(challenge, 0, sizeof challenge);
  requestId = 0;
  attempts = 0;
  linkHeard = false;
  probation = false;  // casa ya recibió el cambio: el SF actual vale
  inflightSf = 0;
  state = State::HelloQueued;
}

void failConnection(const char* reason) {
  Serial.printf("[tunnel] ERROR: %s; cerrando TCP\n", reason);
  if (clientActive) client.stop();
  clientActive = false;
  newSession();
}

bool transmit() {
  if (Radio::dutyWaitMs()) return false;
  if (!Radio::send(txFrame, txLen)) {
    failConnection("error de radio");
    return false;
  }
  if (txHasData) recordTxData();
  sentAt = millis();
  attempts++;
  // Cada copia de una propuesta puede hacer cambiar al garaje: si se pierde
  // su respuesta, no oirá los reintentos hasta que vuelva al SF actual.
  if (inflightSf && attempts <= MAX_ATTEMPTS)
    holdUntil = sentAt + probationMs(curSf, inflightSf) + 4 * retryMs(curSf);
  return true;
}

void beginHello() {
  if (Radio::dutyWaitMs()) return;
  Hello h;
  memcpy(h.session, session, sizeof session);
  if (!seal(HELLO, &h, sizeof h, txFrame, txLen, requestNonce)) {
    failConnection("error al crear HELLO");
    return;
  }
  attempts = 0;
  txHasData = false;
  if (transmit()) state = State::HelloWait;
}

void beginRequest() {
  if (Radio::dutyWaitMs()) return;
  Request req{};
  memcpy(req.session, session, sizeof session);
  memcpy(req.challenge, challenge, sizeof challenge);
  req.id = ++requestId;
  if (!requestId) {
    failConnection("contador agotado");
    return;
  }
  req.nextSf = decideSf();
  if (req.nextSf)
    Serial.printf("[sf] propongo SF%u (margen medio %.1f dB, peor reciente %.1f dB)\n",
                  req.nextSf, marginAvg, recentMin());
  while (clientActive && client.available() && req.size < CHUNK) {
    int byte = client.read();
    if (byte < 0) break;
    req.data[req.size++] = (uint8_t)byte;
  }
  if (!seal(REQUEST, &req, REQ_PREFIX + req.size, txFrame, txLen, requestNonce)) {
    failConnection("error al crear solicitud");
    return;
  }
  attempts = 0;
  txHasData = req.size != 0;
  inflightSf = req.nextSf;
  holdUntil = 0;
  if (transmit()) state = State::RequestWait;
}

void handleResponse(uint8_t type, size_t len, const RxInfo& rx) {
  if (state == State::HelloWait && type == WELCOME && len == sizeof(Welcome)) {
    Welcome msg;
    memcpy(&msg, rxPlain, len);
    if (memcmp(msg.session, session, sizeof session) ||
        memcmp(msg.helloNonce, requestNonce, SEC_NONCE_LEN)) return;
    recordLink(rx);
    memcpy(challenge, msg.challenge, sizeof challenge);
    state = State::Ready;
    lastPoll = millis() - POLL_IDLE_MS;
    nextReqAt = millis() + offTimeMs(curSf, rx.len);
    holdUntil = 0;
    Serial.printf("[tunnel] sesion LoRa establecida en SF%u\n", curSf);
  } else if (state == State::RequestWait && type == RESPONSE &&
             len >= RESP_PREFIX && len <= sizeof(Response)) {
    Response msg{};
    memcpy(&msg, rxPlain, len);
    if (msg.size > CHUNK || len != RESP_PREFIX + msg.size ||
        memcmp(msg.session, session, sizeof session) ||
        memcmp(msg.challenge, challenge, sizeof challenge) ||
        memcmp(msg.requestNonce, requestNonce, SEC_NONCE_LEN) ||
        msg.id != requestId) return;
    if (msg.status) {
      failConnection("error remoto UART");
      return;
    }
    if (msg.size) recordRxData();
    recordLink(rx);
    garBatMv = msg.batMv;
    garPower = msg.power;
    garBatKnown = true;
    garBatAt = millis();
    if (msg.size && clientActive) {
      if (client.write(msg.data, msg.size) != msg.size) {
        failConnection("escritura TCP incompleta");
        return;
      }
    }
    state = State::Ready;
    lastPoll = millis();
    holdUntil = 0;
    inflightSf = 0;
    // El garaje transmitió en el SF actual: respetar su ciclo de trabajo
    nextReqAt = millis() + offTimeMs(curSf, rx.len);

    if (probation && msg.id == probationId) {
      probation = false;
      Serial.printf("[sf] SF%u confirmado\n", curSf);
    }
    float margin = (rx.snr < msg.snrQ / 4.0f ? rx.snr : msg.snrQ / 4.0f) - snrLimit(curSf);
    recordQuality(margin, attempts);

    if (msg.sfAfter != curSf && msg.sfAfter >= SF_MIN && msg.sfAfter <= SF_MAX) {
      bool down = msg.sfAfter > curSf;
      prevSf = curSf;
      setSf(msg.sfAfter, down ? "bajar: margen escaso" : "subir: margen sobrado");
      probation = true;
      probationId = requestId + 1;
      lastSwitchAt = millis();
      resetQuality();
      if (down) blockUp();
    }
  }
}

void serviceNetwork() {
  if (WiFi.status() != WL_CONNECTED) {
    if (clientActive) failConnection("WiFi desconectado");
    serverStarted = false;
    return;
  }
  if (!serverStarted) {
    server.begin();
    server.setNoDelay(true);
    serverStarted = true;
    Serial.printf("[tunnel] TCP %s:%u (LAN de confianza)\n",
                  WiFi.localIP().toString().c_str(), TCP_PORT);
  }
  if (clientActive && !client.connected()) {
    client.stop();
    clientActive = false;
    Serial.println("[tunnel] TCP desconectado; nueva sesion");
    newSession();
  }
  if (server.hasClient()) {
    WiFiClient incoming = server.available();
#if TUNNEL_RESTRICT_IP
    if (incoming.remoteIP() != allowedIp) {
      Serial.printf("[tunnel] cliente TCP rechazado: %s\n", incoming.remoteIP().toString().c_str());
      incoming.stop();
    } else
#endif
    if (clientActive) {
      incoming.stop();
      Serial.println("[tunnel] segundo cliente TCP rechazado");
    } else {
      client = incoming;
      clientActive = true;
      client.setNoDelay(true);
      Serial.println("[tunnel] cliente TCP conectado");
    }
  }
}

void serviceHome() {
  serviceNetwork();
  if (state == State::HelloQueued) {
    beginHello();
  } else if (state == State::Ready) {
    if ((int32_t)(millis() - nextReqAt) >= 0 &&
        ((clientActive && client.available()) || millis() - lastPoll >= POLL_IDLE_MS))
      beginRequest();
  } else if (millis() - sentAt >= retryMs(curSf) && !Radio::dutyWaitMs()) {
    if (probation && state == State::RequestWait && requestId == probationId && attempts >= 2) {
      // El SF nuevo no funciona: volver al anterior y repetir la misma trama.
      // El garaje también vuelve al acabar su periodo de prueba.
      uint8_t failed = curSf;
      setSf(prevSf, "el SF nuevo no responde");
      probation = false;
      attempts = 0;
      holdUntil = millis() + probationMs(prevSf, failed) + 4 * retryMs(prevSf);
      resetQuality();
      blockUp();
      transmit();
    } else if (attempts >= MAX_ATTEMPTS && (int32_t)(millis() - holdUntil) >= 0) {
      holdUntil = 0;
      probation = false;
      resetQuality();
      setSf(SF_SAFE, "enlace perdido");
      failConnection("sin respuesta LoRa");
    } else {
      Serial.printf("[tunnel] reintento %u (SF%u)\n", attempts + 1, curSf);
      transmit();
    }
  }
}
#else
constexpr uart_port_t UART_PORT = UART_NUM_2;
constexpr int UART_RX = 13, UART_TX = 14;
constexpr size_t QUEUE_SIZE = 4096;
uint8_t queue[QUEUE_SIZE];
size_t queueHead = 0, queueLen = 0;
QueueHandle_t uartEvents = nullptr;
uint8_t session[8], challenge[8], helloNonce[SEC_NONCE_LEN];
uint8_t cachedRequestNonce[SEC_NONCE_LEN], cachedFrame[FRAME_MAX];
size_t cachedLen = 0, pendingLen = 0;
uint32_t lastId = 0, lastActivity = 0, responseAt = 0;
bool active = false, responsePending = false, uartError = false;
bool pendingHasData = false;
Response cachedReply;  // en claro, para re-cifrarla si llega un duplicado
size_t cachedPlainLen = 0;

// --- SF automático: el garaje cambia cuando casa lo pide ---
uint8_t pendingSf = 0;            // cambiar tras enviar la respuesta en curso
bool gProbation = false;          // SF nuevo aún sin confirmar por casa
uint8_t gPrevSf = 0;
uint32_t gSwitchAt = 0, gProbationMs = 0, gSwitchId = 0, lastValidRx = 0;

void confirmSf() {
  if (!gProbation) return;
  gProbation = false;
  Serial.printf("[sf] SF%u confirmado\n", curSf);
}

int8_t snrQuarter(float snr) {
  long q = lroundf(snr * 4);
  return (int8_t)(q < -128 ? -128 : q > 127 ? 127 : q);
}

void resetUart() {
  queueHead = queueLen = 0;
  uartError = false;
#if !TUNNEL_LOOPBACK
  uart_flush_input(UART_PORT);
  xQueueReset(uartEvents);
#endif
}

bool appendQueue(const uint8_t* data, size_t len) {
  if (len > QUEUE_SIZE - queueLen) {
    Serial.println("[tunnel] ERROR: buffer UART lleno");
    uartError = true;
    return false;
  }
  for (size_t i = 0; i < len; i++) queue[(queueHead + queueLen + i) % QUEUE_SIZE] = data[i];
  queueLen += len;
  return true;
}

void drainUart() {
#if !TUNNEL_LOOPBACK
  uart_event_t event;
  while (xQueueReceive(uartEvents, &event, 0)) {
    if (event.type == UART_FIFO_OVF || event.type == UART_BUFFER_FULL) {
      Serial.println("[tunnel] ERROR: desbordamiento UART");
      uartError = true;
      uart_flush_input(UART_PORT);
    }
  }
  uint8_t buf[128];
  size_t available = 0;
  if (uart_get_buffered_data_len(UART_PORT, &available) != ESP_OK) {
    uartError = true;
    Serial.println("[tunnel] ERROR consultando UART");
    return;
  }
  while (available) {
    int n = uart_read_bytes(UART_PORT, buf, available < sizeof buf ? available : sizeof buf, 0);
    if (n <= 0) break;
    if (active && !appendQueue(buf, (size_t)n)) return;
    available -= n;
  }
#endif
}

void scheduleFrame(const uint8_t* bytes, size_t len, bool hasData) {
  if (txFrame != bytes) memcpy(txFrame, bytes, len);
  pendingLen = len;
  pendingHasData = hasData;
  responseAt = millis();
  responsePending = true;
}

void receiveHello(size_t len, const RxInfo& rx) {
  if (len != sizeof(Hello)) return;
  Hello msg;
  memcpy(&msg, rxPlain, len);
  bool same = active && !memcmp(session, msg.session, sizeof session) &&
              !memcmp(helloNonce, rxNonce, SEC_NONCE_LEN);
  confirmSf();  // casa solo habla en este SF si aceptó el cambio
  if (!same) {
    if (active && millis() - lastActivity < sessionIdleMs()) return;
    memcpy(session, msg.session, sizeof session);
    memcpy(helloNonce, rxNonce, SEC_NONCE_LEN);
    esp_fill_random(challenge, sizeof challenge);
    resetUart();
    lastId = 0;
    cachedLen = 0;
    active = true;
    Serial.println("[tunnel] nueva sesion");
  }
  recordLink(rx);
  lastActivity = millis();
  Welcome reply;
  memcpy(reply.session, session, sizeof session);
  memcpy(reply.helloNonce, helloNonce, SEC_NONCE_LEN);
  memcpy(reply.challenge, challenge, sizeof challenge);
  size_t n = 0;
  if (seal(WELCOME, &reply, sizeof reply, txFrame, n, txNonce))
    scheduleFrame(txFrame, n, false);
}

void receiveRequest(size_t len, const RxInfo& rx) {
  if (!active || len < REQ_PREFIX || len > sizeof(Request)) return;
  Request req{};
  memcpy(&req, rxPlain, len);
  if (req.size > CHUNK || len != REQ_PREFIX + req.size ||
      memcmp(req.session, session, sizeof session) ||
      memcmp(req.challenge, challenge, sizeof challenge)) return;
  if (gProbation && req.id >= gSwitchId + 2) confirmSf();  // casa oyó el SF nuevo
  if (req.id == lastId && cachedLen) {
    if (memcmp(cachedRequestNonce, rxNonce, SEC_NONCE_LEN)) return;
    if (req.size) recordRxData();
    recordLink(rx);
    lastActivity = millis();
    // Duplicado: casa no recibió la respuesta. Se repite sin cambiar de SF
    // (el cambio solo se hace con la primera copia).
    cachedReply.snrQ = snrQuarter(rx.snr);
    cachedReply.sfAfter = curSf;
    if (!seal(RESPONSE, &cachedReply, cachedPlainLen, cachedFrame, cachedLen, txNonce)) return;
    pendingSf = 0;
    scheduleFrame(cachedFrame, cachedLen, cachedReply.size != 0);
    return;
  }
  if (req.id != lastId + 1 || !req.id) return;
  if (req.size) recordRxData();
  recordLink(rx);
  lastActivity = millis();
  lastId = req.id;
  memcpy(cachedRequestNonce, rxNonce, SEC_NONCE_LEN);

  if (req.size) {
#if TUNNEL_LOOPBACK
    appendQueue(req.data, req.size);
#else
    if (uart_write_bytes(UART_PORT, req.data, req.size) != req.size) {
      uartError = true;
      Serial.println("[tunnel] ERROR escribiendo UART");
    }
#endif
  }
  Response reply{};
  memcpy(reply.session, session, sizeof session);
  memcpy(reply.challenge, challenge, sizeof challenge);
  memcpy(reply.requestNonce, rxNonce, SEC_NONCE_LEN);
  reply.id = req.id;
  reply.status = uartError ? 1 : 0;
  reply.batMv = Battery::mv();
  reply.power = Battery::powerKnown() ? PWR_KNOWN | (Battery::external() ? PWR_EXTERNAL : 0) : 0;
  reply.snrQ = snrQuarter(rx.snr);
  reply.sfAfter = curSf;
  pendingSf = 0;
  if (req.nextSf >= SF_MIN && req.nextSf <= SF_MAX && req.nextSf != curSf && !gProbation) {
    reply.sfAfter = req.nextSf;
    pendingSf = req.nextSf;
    gSwitchId = req.id;
  }
  reply.size = queueLen < CHUNK ? (uint8_t)queueLen : CHUNK;
  for (size_t i = 0; i < reply.size; i++) reply.data[i] = queue[(queueHead + i) % QUEUE_SIZE];
  if (!seal(RESPONSE, &reply, RESP_PREFIX + reply.size, cachedFrame, cachedLen, txNonce)) {
    active = false;
    Serial.println("[tunnel] ERROR creando respuesta");
    return;
  }
  cachedReply = reply;
  cachedPlainLen = RESP_PREFIX + reply.size;
  queueHead = (queueHead + reply.size) % QUEUE_SIZE;
  queueLen -= reply.size;
  scheduleFrame(cachedFrame, cachedLen, reply.size != 0);
}

void serviceGarage() {
  drainUart();
  if (millis() - lastBatRead >= BATTERY_READ_MS) {
    lastBatRead = millis();
    Battery::read();
  }
  if (responsePending && millis() - responseAt >= TURNAROUND_MS && !Radio::dutyWaitMs()) {
    if (!Radio::send(txFrame, pendingLen)) {
      Serial.println("[tunnel] ERROR enviando respuesta");
    } else if (pendingHasData) {
      recordTxData();
    }
    responsePending = false;
    if (pendingSf) {
      gPrevSf = curSf;
      setSf(pendingSf, "pedido por casa");
      gProbation = true;
      gSwitchAt = lastValidRx = millis();
      gProbationMs = probationMs(gPrevSf, curSf);
      pendingSf = 0;
    }
  }
  if (gProbation && millis() - gSwitchAt >= gProbationMs) {
    gProbation = false;
    lastValidRx = lastActivity = millis();  // la sesión sigue: casa reintenta aquí
    setSf(gPrevSf, "casa no confirma");
  }
  // Sin tramas válidas mucho tiempo: al SF más robusto, donde casa acaba yendo
  uint32_t lostMs = 6 * retryMs(curSf);
  if (lostMs < LOST_MIN_MS) lostMs = LOST_MIN_MS;
  if (!gProbation && !responsePending && curSf != SF_SAFE && millis() - lastValidRx >= lostMs) {
    lastValidRx = millis();
    setSf(SF_SAFE, "enlace perdido");
  }
  if (active && !gProbation && millis() - lastActivity >= sessionIdleMs() && !responsePending) {
    Serial.println("[tunnel] sesion caducada");
    active = false;
    resetUart();
  }
}
#endif
}

void setup() {
  Serial.begin(115200);
  Display::begin();
  showLink(false);
  if (!Radio::begin() || !Secure::begin() || Secure::usingExampleKey()) {
    Serial.println("[tunnel] ERROR radio/cifrado o clave de ejemplo");
    while (true) delay(1000);
  }
  setSf(SF_START, "arranque");
#if TUNNEL_HOME
#if TUNNEL_RESTRICT_IP
  if (!allowedIp.fromString(TUNNEL_ALLOWED_IP) || allowedIp == IPAddress(0, 0, 0, 0)) {
    Serial.println("[tunnel] ERROR IP de cliente permitida no valida");
    while (true) delay(1000);
  }
#else
  Serial.println("[tunnel] AVISO: TCP sin filtro IP, autenticacion ni cifrado");
#endif
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  newSession();
  Serial.println("[tunnel] casa iniciada");
#else
  Battery::begin();
  if (Battery::present())
    Serial.printf("[tunnel] bateria %u mV, %s\n", Battery::mv(), Battery::external() ? "con USB" : "sin USB");
#if !TUNNEL_LOOPBACK
  uart_config_t cfg{};
  cfg.baud_rate = 115200;
  cfg.data_bits = UART_DATA_8_BITS;
  cfg.parity = UART_PARITY_DISABLE;
  cfg.stop_bits = UART_STOP_BITS_1;
  cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
  cfg.source_clk = UART_SCLK_APB;
  if (uart_driver_install(UART_PORT, 8192, 1024, 128, &uartEvents, 0) != ESP_OK ||
      uart_param_config(UART_PORT, &cfg) != ESP_OK ||
      uart_set_pin(UART_PORT, UART_TX, UART_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK ||
      gpio_pullup_en(static_cast<gpio_num_t>(UART_RX)) != ESP_OK) {
    Serial.println("[tunnel] ERROR inicializando UART");
    while (true) delay(1000);
  }
  Serial.println("[tunnel] garaje UART RX13 TX14 (sin tarjeta SD)");
#else
  Serial.println("[tunnel] garaje MODO LOOPBACK: no conectar Zigbee2MQTT");
#endif
#endif
}

void loop() {
  RxInfo rx;
  uint8_t type;
  size_t len;
  if (Radio::poll(rxFrame, sizeof rxFrame, rx) && open(rx, type, len)) {
#if TUNNEL_HOME
    handleResponse(type, len, rx);
#else
    lastValidRx = millis();
    if (!responsePending) {
      if (type == HELLO) receiveHello(len, rx);
      else if (type == REQUEST) receiveRequest(len, rx);
    }
#endif
  }
#if TUNNEL_HOME
  serviceHome();
#else
  serviceGarage();
#endif
  if (txSeen && millis() - lastTxData >= ACTIVITY_MS) txSeen = false;
  if (rxSeen && millis() - lastRxData >= ACTIVITY_MS) rxSeen = false;
  if (txSeen != displayedTx || rxSeen != displayedRx || millis() - lastDisplay >= DISPLAY_REFRESH_MS) {
    displayedTx = txSeen;
    displayedRx = rxSeen;
    lastDisplay = millis();
#if TUNNEL_HOME
    showLink(state == State::Ready || state == State::RequestWait);
#else
    showLink(active);
#endif
  }
  delay(1);
}
