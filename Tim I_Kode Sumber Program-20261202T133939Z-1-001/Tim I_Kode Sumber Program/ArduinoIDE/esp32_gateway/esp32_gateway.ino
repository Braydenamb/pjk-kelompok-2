// esp32_gateway/esp32_gateway.ino
// Status: ADA PERUBAHAN (Integrasi Backup MicroSD via SPI)
// Penerima LoRa E220 (UART) -> Backup MicroSD (SPI) + Publisher MQTT (Wi-Fi)

#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <SPI.h> // [BARU: SPI MicroSD]
#include <SD.h>  // [BARU: SPI MicroSD]

// ============ GANTI SESUAI JARINGAN ANDA ============
const char* WIFI_SSID     = "dikkk";
const char* WIFI_PASSWORD = "0987654321";
const char* MQTT_BROKER   = "10.66.203.137"; // Ganti dengan IPv4 laptop penerima
const uint16_t MQTT_PORT  = 1883;
// ====================================================

// Topik MQTT
const char* TOPIC_META  = "lora/image/meta";
const char* TOPIC_CHUNK = "lora/image/chunk";
const char* TOPIC_END   = "lora/image/end";

// Pin Wiring LoRa E220-900T22D (UART2)
#define LORA_RX_PIN   16  // Sambung ke TXD E220
#define LORA_TX_PIN   17  // Sambung ke RXD E220
#define LORA_M0_PIN   19  // Sambung ke M0 E220
#define LORA_M1_PIN   18  // Sambung ke M1 E220
#define LORA_AUX_PIN  4   // Sambung ke AUX E220

// Pin Wiring MicroSD Module (HSPI) // [BARU: SPI MicroSD]
#define SD_SCK_PIN    14  // Sambung ke SCK MicroSD
#define SD_MISO_PIN   26  // Sambung ke MISO MicroSD (aman saat boot)
#define SD_MOSI_PIN   13  // Sambung ke MOSI MicroSD
#define SD_CS_PIN     15  // Sambung ke CS MicroSD

#define LED_PIN       2   // LED biru bawaan ESP32

// Konstanta Protokol Frame
#define SOF1          0xAA
#define SOF2          0x55
#define PKT_START     0x01
#define PKT_DATA      0x02
#define PKT_END       0x03
#define PKT_ACK       0x06
#define MAX_PAYLOAD   180

WiFiClient espClient;
PubSubClient mqttClient(espClient);

// Objek SPI & File MicroSD // [BARU: SPI MicroSD]
SPIClass spiSD(HSPI);
bool sdReady = false;
File sdFile;
String currentSdPath = "";
int32_t lastWrittenSeq = -1;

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

// [BARU: SPI MicroSD] Inisialisasi bus HSPI & kartu SD
bool initMicroSD() {
  spiSD.begin(SD_SCK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);
  if (!SD.begin(SD_CS_PIN, spiSD, 4000000)) { // Clock 4 MHz agar stabil di kabel jumper
    return false;
  }
  return (SD.cardType() != CARD_NONE);
}

struct FrameParser {
  enum State { WAIT_SOF1, WAIT_SOF2, READ_HEADER, READ_BODY };
  State state = WAIT_SOF1;
  uint8_t raw[4 + MAX_PAYLOAD + 2];
  size_t idx = 0;
  size_t expectedBody = 0;
  uint32_t lastByteMs = 0;

  uint8_t type() const { return raw[0]; }
  uint16_t seq() const { return ((uint16_t)raw[1] << 8) | raw[2]; }
  uint8_t len() const { return raw[3]; }
  const uint8_t* payload() const { return &raw[4]; }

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

void sendAck(uint16_t seq) {
  uint8_t buf[8];
  buf[0] = SOF1;
  buf[1] = SOF2;
  buf[2] = PKT_ACK;
  buf[3] = (seq >> 8) & 0xFF;
  buf[4] = seq & 0xFF;
  buf[5] = 0;
  uint16_t crc = calcCRC16(&buf[2], 4);
  buf[6] = (crc >> 8) & 0xFF;
  buf[7] = crc & 0xFF;

  delay(25);
  waitAux();
  Serial2.write(buf, sizeof(buf));
  Serial2.flush();
  waitAux();
}

void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  Serial.print("[GW] Menghubungkan Wi-Fi ");
  Serial.println(WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.print("\n[GW] Wi-Fi terhubung! IP ESP32: ");
  Serial.println(WiFi.localIP());
}

void connectMQTT() {
  while (!mqttClient.connected()) {
    Serial.print("[GW] Menghubungkan MQTT Broker ");
    Serial.print(MQTT_BROKER);
    Serial.print(" ... ");
    String clientId = "ESP32-LoRa-GW-" + String((uint32_t)ESP.getEfuseMac(), HEX);
    if (mqttClient.connect(clientId.c_str())) {
      Serial.println("TERHUBUNG!");
    } else {
      Serial.print("gagal (rc=");
      Serial.print(mqttClient.state());
      Serial.println("), coba lagi 2 detik...");
      delay(2000);
    }
  }
}

FrameParser loraParser;

void setup() {
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);

  Serial.begin(115200);
  delay(500);

  if (configureE220()) {
    Serial.println("[GW] E220 (UART) OK: 922.125 MHz | 10 dBm | 62.5 kbps");
  } else {
    Serial.println("[GW] ERROR: E220 tidak merespons!");
  }

  // [BARU: SPI MicroSD] Cek modul SD saat booting
  sdReady = initMicroSD();
  if (sdReady) {
    Serial.printf("[GW] MicroSD (SPI) OK! Kapasitas: %llu MB\n", SD.cardSize() / (1024 * 1024));
  } else {
    Serial.println("[GW] PERINGATAN: MicroSD (SPI) tidak terdeteksi! Cek wiring SCK/MISO/MOSI/CS & VIN 5V.");
  }

  connectWiFi();
  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  mqttClient.setBufferSize(512);
  connectMQTT();
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) connectWiFi();
  if (!mqttClient.connected()) connectMQTT();
  mqttClient.loop();

  while (Serial2.available()) {
    if (loraParser.feed(Serial2.read())) {
      digitalWrite(LED_PIN, HIGH);
      uint8_t type = loraParser.type();
      uint16_t seq = loraParser.seq();
      uint8_t len  = loraParser.len();
      const uint8_t *payload = loraParser.payload();

      if (type == PKT_START && len >= 10) {
        uint32_t totalSize = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
                             ((uint32_t)payload[2] << 8)  | payload[3];
        uint16_t totalChunks = ((uint16_t)payload[4] << 8) | payload[5];
        uint32_t fileCrc = ((uint32_t)payload[6] << 24) | ((uint32_t)payload[7] << 16) |
                           ((uint32_t)payload[8] << 8)  | payload[9];

        char fname[65];
        size_t nameLen = min((size_t)(len - 10), (size_t)64);
        memcpy(fname, &payload[10], nameLen);
        fname[nameLen] = '\0';

        // [BARU: SPI MicroSD] Buat file backup lokal di MicroSD
        if (sdReady) {
          if (sdFile) sdFile.close();
          currentSdPath = "/rx_" + String(fname);
          if (SD.exists(currentSdPath)) SD.remove(currentSdPath);
          sdFile = SD.open(currentSdPath, FILE_WRITE);
          lastWrittenSeq = -1;
          if (sdFile) {
            Serial.printf("[GW-SPI] Membuka file backup SD: %s\n", currentSdPath.c_str());
          }
        }

        char jsonBuf[192];
        snprintf(jsonBuf, sizeof(jsonBuf),
                 "{\"size\":%lu,\"chunks\":%u,\"crc\":%lu,\"name\":\"%s\"}",
                 (unsigned long)totalSize, totalChunks, (unsigned long)fileCrc, fname);

        if (mqttClient.publish(TOPIC_META, jsonBuf)) {
          Serial.printf("[GW] START: %s (%lu B, %u chunk)\n", fname, (unsigned long)totalSize, totalChunks);
          sendAck(seq);
        }
      }
      else if (type == PKT_DATA) {
        // [BARU: SPI MicroSD] Tulis chunk berurutan ke SD (cegah duplikat saat retry)
        if (sdReady && sdFile && (int32_t)seq == lastWrittenSeq + 1) {
          sdFile.write(payload, len);
          lastWrittenSeq = seq;
          if (seq % 20 == 0) sdFile.flush();
        }

        uint8_t mqttBuf[2 + MAX_PAYLOAD];
        mqttBuf[0] = (seq >> 8) & 0xFF;
        mqttBuf[1] = seq & 0xFF;
        memcpy(&mqttBuf[2], payload, len);

        if (mqttClient.publish(TOPIC_CHUNK, mqttBuf, 2 + len)) {
          if (seq % 20 == 0) {
            Serial.printf("[GW] Relay MQTT + Simpan SD (SPI) chunk #%u\n", seq);
          }
          sendAck(seq);
        }
      }
      else if (type == PKT_END) {
        // [BARU: SPI MicroSD] Tutup & simpan permanen file backup di MicroSD
        if (sdReady && sdFile) {
          sdFile.flush();
          sdFile.close();
          Serial.printf("[GW-SPI] Backup gambar selesai disimpan di SD: %s\n", currentSdPath.c_str());
        }

        if (mqttClient.publish(TOPIC_END, "DONE")) {
          Serial.println("[GW] END: Transfer selesai diteruskan ke MQTT.");
          sendAck(seq);
        }
      }

      digitalWrite(LED_PIN, LOW);
    }
  }
}
