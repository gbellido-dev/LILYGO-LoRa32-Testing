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
#include "../include/secrets.h"
#ifndef TUNNEL_ALLOWED_IP
#error "Define TUNNEL_ALLOWED_IP en ZigbeeTunnel/include/secrets.h"
#endif
#else
#include <driver/uart.h>
#endif

#ifndef TUNNEL_HOME
#error "TUNNEL_HOME must be defined"
#endif

namespace {
constexpr uint8_t MAGIC = 0xD7;
constexpr uint8_t VERSION = 2;  // v2: RESPONSE lleva la batería del garaje
constexpr size_t CHUNK = 32;
constexpr size_t FRAME_MAX = 128;
constexpr uint32_t RETRY_MS = 2500;
constexpr uint8_t MAX_ATTEMPTS = 5;
constexpr uint32_t SESSION_IDLE_MS = 15000;
constexpr uint32_t POLL_IDLE_MS = 1000;
constexpr uint32_t TURNAROUND_MS = 50;
constexpr uint32_t LINK_FRESH_MS = 30000;
constexpr uint32_t DISPLAY_REFRESH_MS = 2000;
constexpr uint32_t BATTERY_READ_MS = 10000;
constexpr uint8_t PWR_KNOWN = 0x01, PWR_EXTERNAL = 0x02;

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
  uint8_t size;
  uint8_t data[CHUNK];
};
constexpr size_t REQ_PREFIX = offsetof(Request, data);
constexpr size_t RESP_PREFIX = offsetof(Response, data);
constexpr size_t HEADER = 3;
static_assert(HEADER + SEC_OVERHEAD + sizeof(Response) <= FRAME_MAX, "frame too large");

uint8_t rxFrame[FRAME_MAX], txFrame[FRAME_MAX], rxPlain[sizeof(Response)];
uint8_t txNonce[SEC_NONCE_LEN], rxNonce[SEC_NONCE_LEN];
bool linkHeard = false;
uint32_t lastLinkRx = 0, lastDisplay = 0;
float linkRssi = 0;
// Batería del garaje tal como se ve en este nodo (en casa, la recibida)
uint16_t garBatMv = 0;
uint8_t garPower = 0;
bool garBatKnown = false;
uint32_t garBatAt = 0, lastBatRead = 0;

void recordLink(const RxInfo& rx) {
  linkHeard = true;
  lastLinkRx = millis();
  linkRssi = rx.rssi;
}

void showLink(bool sessionActive) {
  bool linked = sessionActive && linkHeard && millis() - lastLinkRx < LINK_FRESH_MS;
  char signal[24];
  if (linked) snprintf(signal, sizeof signal, "RSSI %.0f dBm", linkRssi);
  else snprintf(signal, sizeof signal, "RSSI -- dBm");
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
  Display::showLink("CASA", linked, signal, line);
#else
  Display::showLink("GARAJE", linked, signal, line);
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
IPAddress allowedIp;
enum class State { HelloQueued, HelloWait, Ready, RequestWait };
State state = State::HelloQueued;
uint8_t session[8], challenge[8], requestNonce[SEC_NONCE_LEN];
uint32_t requestId = 0, sentAt = 0, lastPoll = 0;
uint8_t attempts = 0;
size_t txLen = 0;
bool serverStarted = false;

void newSession() {
  esp_fill_random(session, sizeof session);
  memset(challenge, 0, sizeof challenge);
  requestId = 0;
  attempts = 0;
  linkHeard = false;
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
  sentAt = millis();
  attempts++;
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
    Serial.println("[tunnel] sesion LoRa establecida");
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
    if (incoming.remoteIP() != allowedIp) {
      Serial.printf("[tunnel] cliente TCP rechazado: %s\n", incoming.remoteIP().toString().c_str());
      incoming.stop();
    } else if (clientActive) {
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
    if ((clientActive && client.available()) || millis() - lastPoll >= POLL_IDLE_MS)
      beginRequest();
  } else if (millis() - sentAt >= RETRY_MS && !Radio::dutyWaitMs()) {
    if (attempts >= MAX_ATTEMPTS) {
      failConnection("sin respuesta LoRa");
    } else {
      Serial.printf("[tunnel] reintento %u\n", attempts + 1);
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

void scheduleFrame(const uint8_t* bytes, size_t len) {
  if (txFrame != bytes) memcpy(txFrame, bytes, len);
  pendingLen = len;
  responseAt = millis();
  responsePending = true;
}

void receiveHello(size_t len, const RxInfo& rx) {
  if (len != sizeof(Hello)) return;
  Hello msg;
  memcpy(&msg, rxPlain, len);
  bool same = active && !memcmp(session, msg.session, sizeof session) &&
              !memcmp(helloNonce, rxNonce, SEC_NONCE_LEN);
  if (!same) {
    if (active && millis() - lastActivity < SESSION_IDLE_MS) return;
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
    scheduleFrame(txFrame, n);
}

void receiveRequest(size_t len, const RxInfo& rx) {
  if (!active || len < REQ_PREFIX || len > sizeof(Request)) return;
  Request req{};
  memcpy(&req, rxPlain, len);
  if (req.size > CHUNK || len != REQ_PREFIX + req.size ||
      memcmp(req.session, session, sizeof session) ||
      memcmp(req.challenge, challenge, sizeof challenge)) return;
  if (req.id == lastId && cachedLen) {
    if (memcmp(cachedRequestNonce, rxNonce, SEC_NONCE_LEN)) return;
    recordLink(rx);
    lastActivity = millis();
    scheduleFrame(cachedFrame, cachedLen);
    return;
  }
  if (req.id != lastId + 1 || !req.id) return;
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
  reply.size = queueLen < CHUNK ? (uint8_t)queueLen : CHUNK;
  for (size_t i = 0; i < reply.size; i++) reply.data[i] = queue[(queueHead + i) % QUEUE_SIZE];
  if (!seal(RESPONSE, &reply, RESP_PREFIX + reply.size, cachedFrame, cachedLen, txNonce)) {
    active = false;
    Serial.println("[tunnel] ERROR creando respuesta");
    return;
  }
  queueHead = (queueHead + reply.size) % QUEUE_SIZE;
  queueLen -= reply.size;
  scheduleFrame(cachedFrame, cachedLen);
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
    }
    responsePending = false;
  }
  if (active && millis() - lastActivity >= SESSION_IDLE_MS && !responsePending) {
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
#if TUNNEL_HOME
  if (!allowedIp.fromString(TUNNEL_ALLOWED_IP) || allowedIp == IPAddress(0, 0, 0, 0)) {
    Serial.println("[tunnel] ERROR IP de cliente permitida no valida");
    while (true) delay(1000);
  }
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
  if (millis() - lastDisplay >= DISPLAY_REFRESH_MS) {
    lastDisplay = millis();
#if TUNNEL_HOME
    showLink(state == State::Ready || state == State::RequestWait);
#else
    showLink(active);
#endif
  }
  delay(1);
}
