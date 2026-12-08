#include <Arduino.h>
#include <string.h>
#include "config.h"
#include "radio.h"
#include "secure.h"

#ifndef PROBE_HOME
#error "Define PROBE_HOME as 1 for home or 0 for garage"
#endif

namespace {
constexpr uint8_t MAGIC = 0xD6;
constexpr uint8_t REQUEST = 1;
constexpr uint8_t RESPONSE = 2;
constexpr size_t MAX_DATA = 112;
constexpr size_t HEADER_SIZE = 3;
constexpr size_t MAX_FRAME = HEADER_SIZE + SEC_OVERHEAD + SEC_NONCE_LEN + MAX_DATA;
constexpr uint32_t TURNAROUND_MS = 50;

uint8_t rxFrame[MAX_FRAME];
uint8_t plain[SEC_NONCE_LEN + MAX_DATA];
uint8_t frame[MAX_FRAME];

#if PROBE_HOME
constexpr size_t SIZES[] = {16, 48, 112};
constexpr uint8_t TRIALS = 5;
constexpr uint32_t TIMEOUT_MS = 10000;
constexpr uint32_t ZBOSS_ACK_MS = 2000;

enum class State { Idle, Queued, Waiting };
State state = State::Idle;
uint8_t group = 0, trial = 0, seq = 0;
uint8_t requestNonce[SEC_NONCE_LEN];
uint32_t queuedAt = 0, sentAt = 0;
uint32_t completed = 0, missed = 0, overThreshold = 0, minMs = UINT32_MAX, maxMs = 0;
uint64_t totalMs = 0;

void queueTrial() {
  queuedAt = millis();
  state = State::Queued;
}

void reportAndAdvance(bool received, const char* error) {
  uint32_t elapsed = millis() - queuedAt;
  if (received) {
    completed++;
    totalMs += elapsed;
    if (elapsed < minMs) minMs = elapsed;
    if (elapsed > maxMs) maxMs = elapsed;
    if (elapsed >= ZBOSS_ACK_MS) overThreshold++;
    Serial.printf("RESULT size=%u trial=%u rtt_ms=%lu over_2s=%s\n",
                  (unsigned)SIZES[group], trial + 1, (unsigned long)elapsed,
                  elapsed >= ZBOSS_ACK_MS ? "yes" : "no");
  } else {
    missed++;
    Serial.printf("RESULT size=%u trial=%u error=%s elapsed_ms=%lu\n",
                  (unsigned)SIZES[group], trial + 1, error, (unsigned long)elapsed);
  }
  trial++;
  if (trial == TRIALS) {
    Serial.printf("SUMMARY size=%u received=%lu failed=%lu over_2s=%lu",
                  (unsigned)SIZES[group], (unsigned long)completed,
                  (unsigned long)missed, (unsigned long)overThreshold);
    if (completed) {
      Serial.printf(" min_ms=%lu avg_ms=%lu max_ms=%lu", (unsigned long)minMs,
                    (unsigned long)(totalMs / completed), (unsigned long)maxMs);
    }
    Serial.println();
    group++;
    trial = 0;
    completed = missed = overThreshold = maxMs = 0;
    minMs = UINT32_MAX;
    totalMs = 0;
    if (group == sizeof(SIZES) / sizeof(SIZES[0])) {
      state = State::Idle;
      Serial.println("END: no demuestra compatibilidad con Zigbee2MQTT; s para repetir");
      return;
    }
  }
  queueTrial();
}

void sendTrial() {
  if (Radio::dutyWaitMs()) return;
  uint8_t header[HEADER_SIZE] = {MAGIC, REQUEST, ++seq};
  for (size_t i = 0; i < SIZES[group]; i++) plain[i] = (uint8_t)(seq + i);
  size_t len = Secure::seal(header, sizeof header, plain, SIZES[group],
                            frame, sizeof frame, requestNonce);
  if (!len || !Radio::send(frame, len)) {
    reportAndAdvance(false, "tx_failed");
    return;
  }
  sentAt = millis();
  state = State::Waiting;
}

void receiveResponse(const RxInfo& rx) {
  if (state != State::Waiting || rx.len != HEADER_SIZE + SEC_OVERHEAD +
      SEC_NONCE_LEN + SIZES[group] || rxFrame[0] != MAGIC ||
      rxFrame[1] != RESPONSE || rxFrame[2] != seq) return;
  uint8_t nonce[SEC_NONCE_LEN];
  if (!Secure::open(rxFrame, rx.len, HEADER_SIZE, plain,
                    SEC_NONCE_LEN + SIZES[group], nonce)) {
    Serial.println("ERROR respuesta no autenticada");
    return;
  }
  if (memcmp(plain, requestNonce, SEC_NONCE_LEN) != 0) return;
  for (size_t i = 0; i < SIZES[group]; i++) {
    if (plain[SEC_NONCE_LEN + i] != (uint8_t)(seq + i)) {
      Serial.println("ERROR datos de respuesta incorrectos");
      return;
    }
  }
  reportAndAdvance(true, nullptr);
}
#else
bool responsePending = false;
uint32_t receivedAt = 0;
size_t responseLen = 0;
uint8_t responseSeq = 0;

void receiveRequest(const RxInfo& rx) {
  if (responsePending || rx.len < HEADER_SIZE + SEC_OVERHEAD ||
      rx.len > HEADER_SIZE + SEC_OVERHEAD + MAX_DATA ||
      rxFrame[0] != MAGIC || rxFrame[1] != REQUEST) return;
  size_t size = rx.len - HEADER_SIZE - SEC_OVERHEAD;
  uint8_t nonce[SEC_NONCE_LEN];
  if (!Secure::open(rxFrame, rx.len, HEADER_SIZE, plain + SEC_NONCE_LEN, size, nonce)) {
    Serial.println("ERROR solicitud no autenticada");
    return;
  }
  memcpy(plain, nonce, SEC_NONCE_LEN);
  responseLen = SEC_NONCE_LEN + size;
  responseSeq = rxFrame[2];
  receivedAt = millis();
  responsePending = true;
}

void sendResponse() {
  if (!responsePending || millis() - receivedAt < TURNAROUND_MS || Radio::dutyWaitMs()) return;
  uint8_t header[HEADER_SIZE] = {MAGIC, RESPONSE, responseSeq};
  uint8_t nonce[SEC_NONCE_LEN];
  size_t len = Secure::seal(header, sizeof header, plain, responseLen,
                            frame, sizeof frame, nonce);
  if (!len || !Radio::send(frame, len)) {
    Serial.println("ERROR envio de respuesta");
  } else {
    Serial.printf("RESPONSE seq=%u data=%u wait_ms=%lu\n", responseSeq,
                  (unsigned)(responseLen - SEC_NONCE_LEN),
                  (unsigned long)(millis() - receivedAt));
  }
  responsePending = false;
}
#endif
}

void setup() {
  Serial.begin(115200);
  if (!Radio::begin() || !Secure::begin()) {
    Serial.println("ERROR inicializando radio o cifrado");
    while (true) delay(1000);
  }
  Serial.printf("ZigbeeProbe %s SF%u %.3f MHz\n",
                PROBE_HOME ? "casa" : "garaje", LINK_SF, (double)LORA_FREQ_MHZ);
  if (Secure::usingExampleKey()) Serial.println("AVISO: clave LoRa de ejemplo");
#if PROBE_HOME
  Serial.println("Escribe s para iniciar 15 intercambios; 115200 baud");
#else
  Serial.println("Esperando solicitudes de casa");
#endif
}

void loop() {
  RxInfo rx;
  if (Radio::poll(rxFrame, sizeof rxFrame, rx)) {
#if PROBE_HOME
    receiveResponse(rx);
#else
    receiveRequest(rx);
#endif
  }
#if PROBE_HOME
  while (Serial.available()) {
    char command = (char)Serial.read();
    if (command == 's' || command == 'S') {
      if (state == State::Idle) {
        group = trial = 0;
        Serial.println("START: 5 intercambios por tamano");
        queueTrial();
      } else {
        Serial.println("Prueba en curso");
      }
    }
  }
  if (state == State::Queued) sendTrial();
  if (state == State::Waiting && millis() - sentAt >= TIMEOUT_MS)
    reportAndAdvance(false, "timeout");
#else
  sendResponse();
#endif
  delay(1);
}
