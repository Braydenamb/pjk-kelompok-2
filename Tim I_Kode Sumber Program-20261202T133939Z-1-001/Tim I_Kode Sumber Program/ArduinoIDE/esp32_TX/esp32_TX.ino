// esp32_tx/esp32_tx.ino
// Pengirim: Laptop (USB UART) <-> ESP32 TX <-> LoRa E220 (UART2)

#include <Arduino.h>

// Pin Wiring LoRa E220-900T22D (UART2)
#define LORA_RX_PIN   16  // Sambung ke TXD E220
#define LORA_TX_PIN   17  // Sambung ke RXD E220
#define LORA_M0_PIN   19  // Sambung ke M0 E220
#define LORA_M1_PIN   18  // Sambung ke M1 E220
#define LORA_AUX_PIN  4   // Sambung ke AUX E220
#define LED_PIN       2   // LED biru bawaan ESP32

// Konstanta Protokol Frame
#define SOF1          0xAA
#define SOF2          0x55
#define PKT_START     0x01
#define PKT_DATA      0x02
#define PKT_END       0x03
#define PKT_ACK       0x06
#define MAX_PAYLOAD   180

uint16_t calcCRC16(const uint8_t *data, size_t len) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < len; i++) {
    crc ^= (uint16_t)data[i] << 8;
    for (uint8_t j = 0; j < 8; j++) {
      if (crc & 0x8000) crc = (crc << 1) ^ 0x1021;
      else crc <<= 1;
    }
  }
  return crc;
}

bool waitAux(uint32_t timeoutMs = 2000) {
  uint32_t start = millis();
  while (digitalRead(LORA_AUX_PIN) == LOW) {
    if (millis() - start > timeoutMs) return false;
    delay(1);
  }
  delay(5);
  return true;
}

bool configureE220() {
  pinMode(LORA_M0_PIN, OUTPUT);
  pinMode(LORA_M1_PIN, OUTPUT);
  pinMode(LORA_AUX_PIN, INPUT);

  digitalWrite(LORA_M0_PIN, HIGH);
  digitalWrite(LORA_M1_PIN, HIGH);
  delay(100);
  waitAux();

  Serial2.setRxBufferSize(1024);
  Serial2.begin(9600, SERIAL_8N1, LORA_RX_PIN, LORA_TX_PIN);
  delay(100);
  while (Serial2.available()) Serial2.read();

  // 922.125 MHz (CH 0x48), UART 115200, Air Rate 62.5 kbps, 10 dBm
  const uint8_t cfgCmd[9] = {0xC0, 0x00, 0x06, 0x00, 0x00, 0xE7, 0x03, 0x48, 0x00};
  Serial2.write(cfgCmd, sizeof(cfgCmd));
  Serial2.flush();

  uint8_t resp[9];
  size_t idx = 0;
  uint32_t t0 = millis();
  while (idx < 9 && (millis() - t0 < 1000)) {
    if (Serial2.available()) {
      resp[idx++] = Serial2.read();
    }
  }

  bool ok = (idx == 9 && resp[0] == 0xC1 && resp[5] == 0xE7 && resp[7] == 0x48);

  digitalWrite(LORA_M0_PIN, LOW);
  digitalWrite(LORA_M1_PIN, LOW);
  delay(100);
  waitAux();

  Serial2.end();
  delay(50);
  Serial2.setRxBufferSize(1024);
  Serial2.begin(115200, SERIAL_8N1, LORA_RX_PIN, LORA_TX_PIN);
  while (Serial2.available()) Serial2.read();

  return ok;
}

struct FrameParser {
  enum State { WAIT_SOF1, WAIT_SOF2, READ_HEADER, READ_BODY };
  State state = WAIT_SOF1;
  uint8_t raw[4 + MAX_PAYLOAD + 2];
  size_t idx = 0;
  size_t expectedBody = 0;
  uint32_t lastByteMs = 0;

  uint8_t type() const { return raw[0]; }
  uint8_t len() const { return raw[3]; }
  size_t totalRawLen() const { return 4 + (size_t)raw[3] + 2; }

  void reset() {
    state = WAIT_SOF1;
    idx = 0;
    expectedBody = 0;
  }

  bool feed(uint8_t b) {
    uint32_t now = millis();
    if (state != WAIT_SOF1 && (now - lastByteMs > 300)) {
      reset();
    }
    lastByteMs = now;

    switch (state) {
      case WAIT_SOF1:
        if (b == SOF1) state = WAIT_SOF2;
        break;
      case WAIT_SOF2:
        if (b == SOF2) {
          idx = 0;
          state = READ_HEADER;
        } else if (b != SOF1) {
          state = WAIT_SOF1;
        }
        break;
      case READ_HEADER:
        raw[idx++] = b;
        if (idx == 4) {
          uint8_t pLen = raw[3];
          if (pLen > MAX_PAYLOAD) {
            reset();
          } else {
            expectedBody = 4 + pLen + 2;
            state = READ_BODY;
          }
        }
        break;
      case READ_BODY:
        raw[idx++] = b;
        if (idx == expectedBody) {
          uint8_t pLen = raw[3];
          uint16_t rxCrc = ((uint16_t)raw[4 + pLen] << 8) | raw[5 + pLen];
          uint16_t calc = calcCRC16(raw, 4 + pLen);
          reset();
          return (rxCrc == calc);
        }
        break;
    }
    return false;
  }
};

FrameParser pcParser;
FrameParser loraParser;

// Perbaikan: menambahkan kata kunci 'struct' di depan FrameParser
void sendFrameToLoRa(const struct FrameParser &fp) {
  uint8_t sof[2] = {SOF1, SOF2};
  waitAux();
  Serial2.write(sof, 2);
  Serial2.write(fp.raw, fp.totalRawLen());
  Serial2.flush();
  waitAux();
}

// Perbaikan: menambahkan kata kunci 'struct' di depan FrameParser
void sendFrameToPC(const struct FrameParser &fp) {
  uint8_t sof[2] = {SOF1, SOF2};
  Serial.write(sof, 2);
  Serial.write(fp.raw, fp.totalRawLen());
  Serial.flush();
}

void setup() {
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);

  Serial.setRxBufferSize(1024);
  Serial.begin(115200);
  delay(500);

  if (configureE220()) {
    Serial.println("[TX] E220 (UART) OK: 922.125 MHz | 10 dBm | 62.5 kbps");
  } else {
    Serial.println("[TX] ERROR: E220 tidak merespons!");
  }
}

void loop() {
  // Terima frame gambar dari Laptop -> teruskan ke LoRa E220
  while (Serial.available()) {
    if (pcParser.feed(Serial.read())) {
      digitalWrite(LED_PIN, HIGH);
      sendFrameToLoRa(pcParser);
      digitalWrite(LED_PIN, LOW);
    }
  }

  // Terima ACK dari LoRa E220 -> teruskan balik ke Laptop
  while (Serial2.available()) {
    if (loraParser.feed(Serial2.read())) {
      if (loraParser.type() == PKT_ACK) {
        sendFrameToPC(loraParser);
      }
    }
  }
}