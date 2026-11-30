/*
 * =========================================================================
 * FIRMWARE ĐAI LƯNG IoT VIỆN DƯỠNG LÃO (ESP PHỤ - TRUYỀN ESP-NOW TỚI ESP CHÍNH)
 * - MPU6050 (Software I2C chống treo bus) + Động học 3D + MLP TinyML (Edge
 * Impulse)
 * - Gửi dữ liệu té ngã / trạng thái vận động / chẩn đoán cảm biến qua ESP-NOW
 *   tới ESP32 Mạch đầu giường (ESP chính / Gateway) để chuyển tiếp về Local
 * MQTT -> Web
 * - Tự động dò kênh Wi-Fi & ghép nối MAC với ESP chính (không cần nhập MAC thủ
 * công)
 * - Nhận ngược lệnh BUZZER_OFF từ Bác sĩ qua ESP chính để tắt còi & đặt lại
 * trạng thái
 * =========================================================================
 */

#include "espnow_protocol.h"
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <te_nga_inferencing.h>

// === CẤU HÌNH ESP-NOW (ESP PHỤ -> ESP CHÍNH ĐẦU GIƯỜNG) ===
static const uint8_t BROADCAST_MAC[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
portMUX_TYPE espnowMux = portMUX_INITIALIZER_UNLOCKED;

uint8_t masterMac[6] = {0};
uint8_t masterChannel = 1;
bool masterPaired = false;
uint16_t txSeq = 1;
uint16_t pendingFallSeq = 0;
int consecutiveSendFails = 0;
unsigned long lastRescanAttempt = 0;
unsigned long lastFallRetryMs = 0;

volatile bool gotDiscoverAck = false;
uint8_t discoveredMac[6] = {0};
volatile uint8_t discoveredChannel = 1;
volatile bool gotMasterAck = false;
volatile uint16_t lastAckedSeq = 0;
volatile bool gotMasterCmd = false;
char pendingMasterCmd[24] = {0};
volatile bool lastTxCallbackDone = false;
volatile bool lastTxOk = false;

// === CHÂN PHẦN CỨNG NGOẠI VI (CHUẨN THEO MẠCH ĐAI LƯNG THỰC TẾ) ===
#define BUZZER_PIN 4
#define LED_PIN 2

int mpu_addr = 0x68;
int sda_pin = 22;
int scl_pin = 21;
bool mpu_connected = false;
float accel_lsb_per_g = 4096.0;
float gyro_lsb_per_deg = 65.5;
int i2c_fail_count = 0;

float ai_threshold_cfg = 0.70;

// === BỘ ĐỆM AI TINYML (gom 1 giây = 50 mẫu x 6 trục) ===
float features[EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE];
int feature_ix = 0;
float ai_te_nga = 0.0;

// === BỘ ĐỆM ĐỘNG HỌC 3D ===
#define HIST_SIZE 25
float a_hist[HIST_SIZE];
int hist_idx = 0;
int sample_count = 0;

float peak_acc = 0.0;
float peak_gyro = 0.0;
float peak_lateral_acc = 0.0;
volatile float live_total_a = 9.8;
volatile float live_std_dev = 0.0;
float live_tilt_angle = 0.0;

// === TRẠNG THÁI HỆ THỐNG ===
volatile bool is_fallen = false;
volatile bool fall_pending_sync = false;
unsigned long fall_trigger_time = 0;
int recovery_count = 0;

int walk_score = 0;
int rest_score = 0;
String current_stable_status = "DUNG / NGOI YEN";
String last_status = "";

// === QUẢN LÝ CÒI BÁO ĐỘNG (ACTIVE BUZZER 5V - GPIO 4) ===
unsigned long last_buzzer_tick = 0;
volatile bool buzzer_output_state = false;
unsigned long last_heartbeat_time = 0;
unsigned long last_mqtt_sync = 0;
unsigned long last_health_report = 0;
bool last_reported_mpu_ok = true;
int consecutive_noise_samples = 0;

// =========================================================================
// GIAO TIẾP SOFTWARE I2C CHỐNG TREO BUS TRÊN ESP32
// =========================================================================
inline void sdaHigh() { pinMode(sda_pin, INPUT_PULLUP); }
inline void sdaLow() {
  digitalWrite(sda_pin, LOW);
  pinMode(sda_pin, OUTPUT);
}
inline void sclHigh() {
  pinMode(scl_pin, INPUT_PULLUP);
  uint32_t t0 = micros();
  while (digitalRead(scl_pin) == LOW && (micros() - t0) < 250) {
  }
}
inline void sclLow() {
  digitalWrite(scl_pin, LOW);
  pinMode(scl_pin, OUTPUT);
}
inline void i2cDelay() { delayMicroseconds(10); }

void swI2cBusRecover() {
  sdaHigh();
  sclHigh();
  delayMicroseconds(10);
  if (digitalRead(sda_pin) == LOW) {
    for (int i = 0; i < 9; i++) {
      sclLow();
      delayMicroseconds(10);
      sclHigh();
      delayMicroseconds(10);
      if (digitalRead(sda_pin) == HIGH)
        break;
    }
  }
}

void swI2cStart() {
  sdaHigh();
  sclHigh();
  i2cDelay();
  sdaLow();
  i2cDelay();
  sclLow();
  i2cDelay();
}

void swI2cStop() {
  sdaLow();
  i2cDelay();
  sclHigh();
  i2cDelay();
  sdaHigh();
  i2cDelay();
}

bool swI2cWriteByte(uint8_t data) {
  for (int i = 7; i >= 0; i--) {
    if (data & (1 << i))
      sdaHigh();
    else
      sdaLow();
    delayMicroseconds(6);
    sclHigh();
    i2cDelay();
    sclLow();
    delayMicroseconds(6);
  }
  sdaHigh();
  delayMicroseconds(6);
  sclHigh();
  i2cDelay();
  bool ack = (digitalRead(sda_pin) == LOW);
  sclLow();
  delayMicroseconds(6);
  return ack;
}

uint8_t swI2cReadByte(bool ack) {
  sdaHigh();
  uint8_t data = 0;
  for (int i = 7; i >= 0; i--) {
    delayMicroseconds(6);
    sclHigh();
    i2cDelay();
    if (digitalRead(sda_pin) == HIGH)
      data |= (1 << i);
    sclLow();
    delayMicroseconds(6);
  }
  if (ack)
    sdaLow();
  else
    sdaHigh();
  delayMicroseconds(6);
  sclHigh();
  i2cDelay();
  sclLow();
  delayMicroseconds(6);
  sdaHigh();
  return data;
}

bool mpuWriteReg(int addr, uint8_t reg, uint8_t val) {
  swI2cStart();
  if (!swI2cWriteByte((addr << 1) | 0)) {
    swI2cStop();
    return false;
  }
  if (!swI2cWriteByte(reg)) {
    swI2cStop();
    return false;
  }
  if (!swI2cWriteByte(val)) {
    swI2cStop();
    return false;
  }
  swI2cStop();
  return true;
}

bool mpuReadBytesOnce(int addr, uint8_t startReg, uint8_t *buf, int len) {
  swI2cStart();
  if (!swI2cWriteByte((addr << 1) | 0)) {
    swI2cStop();
    return false;
  }
  if (!swI2cWriteByte(startReg)) {
    swI2cStop();
    return false;
  }
  swI2cStart();
  if (!swI2cWriteByte((addr << 1) | 1)) {
    swI2cStop();
    return false;
  }
  for (int i = 0; i < len; i++) {
    buf[i] = swI2cReadByte(i < (len - 1));
  }
  swI2cStop();
  return true;
}

bool mpuReadBytes(int addr, uint8_t startReg, uint8_t *buf, int len) {
  if (mpuReadBytesOnce(addr, startReg, buf, len)) {
    return true;
  }
  swI2cBusRecover();
  delayMicroseconds(50);
  return mpuReadBytesOnce(addr, startReg, buf, len);
}

bool initAndConfigMPU(int sda, int scl, int addr) {
  int prevSda = sda_pin;
  int prevScl = scl_pin;
  sda_pin = sda;
  scl_pin = scl;
  swI2cBusRecover();

  if (!mpuWriteReg(addr, 0x6B, 0x00)) {
    sda_pin = prevSda;
    scl_pin = prevScl;
    return false;
  }
  delay(5);

  uint8_t who = 0;
  if (!mpuReadBytes(addr, 0x75, &who, 1) || who == 0x00 || who == 0xFF) {
    sda_pin = prevSda;
    scl_pin = prevScl;
    return false;
  }

  mpuWriteReg(addr, 0x6C, 0x00);

  // Ghi & xác minh thang đo ±8g (4096 LSB/g); không tụt nhầm về 16384 nếu đọc
  // I2C lỗi
  bool accelConfigured = false;
  for (int attempt = 0; attempt < 3; attempt++) {
    mpuWriteReg(addr, 0x1C, 0x10);
    delay(2);
    uint8_t reg1C = 0;
    if (mpuReadBytes(addr, 0x1C, &reg1C, 1)) {
      if ((reg1C & 0x18) == 0x10) {
        accel_lsb_per_g = 4096.0;
        accelConfigured = true;
        break;
      } else if ((reg1C & 0x18) == 0x00 && attempt == 2) {
        accel_lsb_per_g = 16384.0;
        accelConfigured = true;
      }
    }
  }
  if (!accelConfigured) {
    sda_pin = prevSda;
    scl_pin = prevScl;
    return false;
  }

  // Ghi & xác minh thang đo ±500 deg/s (65.5 LSB/deg/s)
  bool gyroConfigured = false;
  for (int attempt = 0; attempt < 3; attempt++) {
    mpuWriteReg(addr, 0x1B, 0x08);
    delay(2);
    uint8_t reg1B = 0;
    if (mpuReadBytes(addr, 0x1B, &reg1B, 1)) {
      if ((reg1B & 0x18) == 0x08) {
        gyro_lsb_per_deg = 65.5;
        gyroConfigured = true;
        break;
      } else if ((reg1B & 0x18) == 0x00 && attempt == 2) {
        gyro_lsb_per_deg = 131.0;
        gyroConfigured = true;
      }
    }
  }
  if (!gyroConfigured) {
    sda_pin = prevSda;
    scl_pin = prevScl;
    return false;
  }

  mpu_addr = addr;
  mpu_connected = true;
  Serial.printf(">>> [MPU6050 OK] (SDA:D%d, SCL:D%d, Addr:0x%02X, "
                "WHO_AM_I:0x%02X, LSB=%.0f)\n",
                sda_pin, scl_pin, mpu_addr, who, accel_lsb_per_g);
  return true;
}

bool reinitPrimaryMPU() {
  int addrs[2] = {0x68, 0x69};
  int primaryPairs[2][2] = {{22, 21}, {21, 22}};
  for (int p = 0; p < 2; p++) {
    for (int a = 0; a < 2; a++) {
      if (initAndConfigMPU(primaryPairs[p][0], primaryPairs[p][1], addrs[a])) {
        return true;
      }
    }
  }
  return false;
}

bool autoDetectMPU() {
  if (reinitPrimaryMPU()) {
    return true;
  }

  int addrs[2] = {0x68, 0x69};
  int candidatePins[] = {22, 21, 23, 19, 18, 5, 15, 25, 26, 27, 32, 33};
  int numPins = sizeof(candidatePins) / sizeof(candidatePins[0]);
  for (int i = 0; i < numPins; i++) {
    for (int j = 0; j < numPins; j++) {
      if (i == j)
        continue;
      int sda = candidatePins[i];
      int scl = candidatePins[j];
      if ((sda == 22 && scl == 21) || (sda == 21 && scl == 22))
        continue;
      for (int a = 0; a < 2; a++) {
        if (initAndConfigMPU(sda, scl, addrs[a])) {
          return true;
        }
      }
    }
  }

  mpu_connected = false;
  Serial.println(">>> [LOI MPU6050] Khong tim thay cam bien MPU6050!");
  return false;
}

// ================= ĐIỀU KHIỂN CÒI & CẢNH BÁO =================
void batCoiBuzzer() {
  is_fallen = true;
  fall_pending_sync = true;
  fall_trigger_time = millis();
  recovery_count = 0;
  current_stable_status = "TE NGA NGUY HIEM";
  Serial.println(
      "\n🚨 [CẢNH BÁO] PHÁT HIỆN TÉ NGÃ! Kích hoạt còi báo động tại chỗ!");
}

void tatCoiBuzzer() {
  buzzer_output_state = false;
  digitalWrite(BUZZER_PIN, LOW);
  digitalWrite(LED_PIN, LOW);
}

void capNhatCoiBuzzer() {
  if (!is_fallen) {
    tatCoiBuzzer();
    return;
  }

  unsigned long current_time = millis();
  if (current_time - fall_trigger_time > 3000) {
    tatCoiBuzzer();
    return;
  }

  unsigned long interval =
      (current_time - fall_trigger_time <= 1200) ? 70 : 110;
  if (current_time - last_buzzer_tick >= interval) {
    last_buzzer_tick = current_time;
    buzzer_output_state = !buzzer_output_state;
    digitalWrite(BUZZER_PIN, buzzer_output_state ? HIGH : LOW);
    digitalWrite(LED_PIN, buzzer_output_state ? HIGH : LOW);
  }
}

// ================= GIAO TIẾP KHÔNG DÂY ESP-NOW (ESP PHỤ -> ESP CHÍNH)
// =================
bool upsertEspNowPeer(const uint8_t *mac, uint8_t ch) {
  esp_now_peer_info_t peerInfo = {};
  memcpy(peerInfo.peer_addr, mac, 6);
  peerInfo.channel = ch;
  peerInfo.ifidx = WIFI_IF_STA;
  peerInfo.encrypt = false;
  if (esp_now_is_peer_exist(mac)) {
    return (esp_now_mod_peer(&peerInfo) == ESP_OK);
  }
  return (esp_now_add_peer(&peerInfo) == ESP_OK);
}

#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 3, 0)
void onEspNowSent(const wifi_tx_info_t *tx_info, esp_now_send_status_t status) {
  (void)tx_info;
  lastTxOk = (status == ESP_NOW_SEND_SUCCESS);
  lastTxCallbackDone = true;
}
#else
void onEspNowSent(const uint8_t *mac_addr, esp_now_send_status_t status) {
  (void)mac_addr;
  lastTxOk = (status == ESP_NOW_SEND_SUCCESS);
  lastTxCallbackDone = true;
}
#endif

void handleEspNowPacket(const uint8_t *srcMac, const uint8_t *incomingData,
                        int len) {
  if (!srcMac || !incomingData || len != (int)sizeof(EspNowPacket))
    return;
  EspNowPacket pkt;
  memcpy(&pkt, incomingData, sizeof(EspNowPacket));
  if (pkt.magic != ESPNOW_MAGIC)
    return;

  portENTER_CRITICAL(&espnowMux);
  if (pkt.type == MSG_DISCOVER_ACK) {
    memcpy(discoveredMac, srcMac, 6);
    discoveredChannel =
        (pkt.channel >= 1 && pkt.channel <= 13) ? pkt.channel : 1;
    gotDiscoverAck = true;
  } else if (pkt.type == MSG_MASTER_ACK) {
    lastAckedSeq = pkt.seq;
    gotMasterAck = true;
  } else if (pkt.type == MSG_MASTER_CMD) {
    strncpy(pendingMasterCmd, pkt.detail, sizeof(pendingMasterCmd) - 1);
    pendingMasterCmd[sizeof(pendingMasterCmd) - 1] = '\0';
    gotMasterCmd = true;
  }
  portEXIT_CRITICAL(&espnowMux);
}

#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
void onEspNowRecv(const esp_now_recv_info_t *info, const uint8_t *incomingData,
                  int len) {
  handleEspNowPacket(info ? info->src_addr : nullptr, incomingData, len);
}
#else
void onEspNowRecv(const uint8_t *srcMac, const uint8_t *incomingData, int len) {
  handleEspNowPacket(srcMac, incomingData, len);
}
#endif

void sendFallAlertToMaster(bool isFall) {
  if (!masterPaired)
    return;

  EspNowPacket pkt = {};
  pkt.magic = ESPNOW_MAGIC;
  pkt.type = MSG_BELT_TELEMETRY;
  pkt.channel = masterChannel;
  if (isFall) {
    if (pendingFallSeq == 0)
      pendingFallSeq = ++txSeq;
    pkt.seq = pendingFallSeq;
    lastFallRetryMs = millis();
  } else {
    pkt.seq = ++txSeq;
  }
  pkt.is_fallen = isFall ? 1 : 0;
  pkt.buzzer_on = buzzer_output_state ? 1 : 0;
  pkt.impact_g = (live_total_a / 9.80665f);
  pkt.tilt_angle = live_tilt_angle;
  pkt.ai_score = ai_te_nga;
  strncpy(pkt.state_desc, current_stable_status.c_str(),
          sizeof(pkt.state_desc) - 1);

  esp_err_t res = esp_now_send(masterMac, (const uint8_t *)&pkt, sizeof(pkt));
  if (res != ESP_OK) {
    consecutiveSendFails++;
  } else if (isFall) {
    Serial.printf(
        "📡 [ESP-NOW Đai Lưng -> ESP Chính] Đã gửi CẢNH BÁO TÉ NGÃ (seq=%u)\n",
        pkt.seq);
  }
}

void publishBeltHealth(const char *status, const char *errCode,
                       const char *detail, bool force) {
  if (!masterPaired)
    return;
  if (!force && millis() - last_health_report < 10000)
    return;
  last_health_report = millis();

  EspNowPacket pkt = {};
  pkt.magic = ESPNOW_MAGIC;
  pkt.type = MSG_BELT_HEALTH;
  pkt.channel = masterChannel;
  pkt.seq = ++txSeq;
  strncpy(pkt.state_desc, status, sizeof(pkt.state_desc) - 1);
  strncpy(pkt.error_code, errCode, sizeof(pkt.error_code) - 1);
  strncpy(pkt.detail, detail, sizeof(pkt.detail) - 1);
  esp_now_send(masterMac, (const uint8_t *)&pkt, sizeof(pkt));
}

bool scanForMasterChannel() {
  lastRescanAttempt = millis();
  Serial.println("🔍 [ESP-NOW] Đang dò kênh & ghép nối với ESP chính (Mạch đầu "
                 "giường)...");

  EspNowPacket req = {};
  req.magic = ESPNOW_MAGIC;
  req.type = MSG_DISCOVER_REQ;
  req.seq = ++txSeq;

  for (uint8_t ch = 1; ch <= 13; ch++) {
    esp_wifi_set_promiscuous(true);
    esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
    esp_wifi_set_promiscuous(false);
    upsertEspNowPeer(BROADCAST_MAC, ch);

    portENTER_CRITICAL(&espnowMux);
    gotDiscoverAck = false;
    portEXIT_CRITICAL(&espnowMux);

    esp_now_send(BROADCAST_MAC, (const uint8_t *)&req, sizeof(req));

    unsigned long t0 = millis();
    bool secondPingSent = false;
    while (millis() - t0 < 80) {
      capNhatCoiBuzzer();
      if (gotDiscoverAck)
        break;
      if (!secondPingSent && (millis() - t0 >= 35)) {
        secondPingSent = true;
        esp_now_send(BROADCAST_MAC, (const uint8_t *)&req, sizeof(req));
      }
      delay(3);
    }

    if (gotDiscoverAck) {
      uint8_t foundMac[6];
      uint8_t foundCh;
      portENTER_CRITICAL(&espnowMux);
      memcpy(foundMac, discoveredMac, 6);
      foundCh = discoveredChannel;
      gotDiscoverAck = false;
      portEXIT_CRITICAL(&espnowMux);

      masterChannel = (foundCh >= 1 && foundCh <= 13) ? foundCh : ch;
      memcpy(masterMac, foundMac, 6);
      esp_wifi_set_promiscuous(true);
      esp_wifi_set_channel(masterChannel, WIFI_SECOND_CHAN_NONE);
      esp_wifi_set_promiscuous(false);
      upsertEspNowPeer(masterMac, masterChannel);
      masterPaired = true;
      consecutiveSendFails = 0;

      Serial.printf("✅ [ESP-NOW] Đã ghép nối ESP chính tại kênh %u | MAC: "
                    "%02X:%02X:%02X:%02X:%02X:%02X\n",
                    masterChannel, masterMac[0], masterMac[1], masterMac[2],
                    masterMac[3], masterMac[4], masterMac[5]);

      if (mpu_connected) {
        publishBeltHealth("OK", "NONE", "MPU6050 san sang (ESP-NOW)", true);
        last_reported_mpu_ok = true;
      } else {
        publishBeltHealth("ERROR", "MPU6050_DISCONNECTED",
                          "Khong tim thay cam bien MPU6050", true);
        last_reported_mpu_ok = false;
      }
      if (fall_pending_sync && is_fallen) {
        sendFallAlertToMaster(true);
      }
      return true;
    }
  }

  Serial.println("⚠️ [ESP-NOW] Chưa thấy ESP chính. Đai đeo vẫn giám sát nội bộ "
                 "và tự dò lại sau 3s.");
  return false;
}

void initEspNowSlave() {
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_POWER_15dBm);
  esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G |
                                         WIFI_PROTOCOL_11N);

  if (esp_now_init() != ESP_OK) {
    Serial.println("❌ [ESP-NOW] Lỗi khởi tạo ESP-NOW!");
    return;
  }
  esp_now_register_send_cb(onEspNowSent);
  esp_now_register_recv_cb(onEspNowRecv);
  Serial.print("📶 [ESP-NOW] MAC Đai lưng (ESP phụ): ");
  Serial.println(WiFi.macAddress());
  scanForMasterChannel();
}

void serviceEspNowSlave() {
  if (lastTxCallbackDone) {
    bool ok = lastTxOk;
    lastTxCallbackDone = false;
    if (ok) {
      consecutiveSendFails = 0;
    } else if (masterPaired) {
      consecutiveSendFails++;
      if (consecutiveSendFails >= 8) {
        masterPaired = false;
        consecutiveSendFails = 0;
        Serial.println(
            "🔄 [ESP-NOW] Mất liên lạc ESP chính, chuẩn bị dò lại kênh...");
      }
    }
  }

  if (gotMasterAck) {
    uint16_t ackSeq;
    portENTER_CRITICAL(&espnowMux);
    ackSeq = lastAckedSeq;
    gotMasterAck = false;
    portEXIT_CRITICAL(&espnowMux);
    consecutiveSendFails = 0;
    if (fall_pending_sync && ackSeq == pendingFallSeq) {
      fall_pending_sync = false;
      pendingFallSeq = 0;
      Serial.printf(
          "✅ [ESP-NOW] ESP chính đã xác nhận nhận cảnh báo té ngã (seq=%u)\n",
          ackSeq);
    }
  }

  if (gotMasterCmd) {
    char cmdBuf[24];
    portENTER_CRITICAL(&espnowMux);
    strncpy(cmdBuf, pendingMasterCmd, sizeof(cmdBuf) - 1);
    cmdBuf[sizeof(cmdBuf) - 1] = '\0';
    gotMasterCmd = false;
    portEXIT_CRITICAL(&espnowMux);

    Serial.printf(">>> [ESP-NOW Nhận lệnh từ ESP chính]: %s\n", cmdBuf);
    if (strstr(cmdBuf, "BUZZER_OFF") != nullptr) {
      is_fallen = false;
      fall_pending_sync = false;
      pendingFallSeq = 0;
      ai_te_nga = 0.0;
      peak_acc = 0.0;
      peak_gyro = 0.0;
      tatCoiBuzzer();
      current_stable_status = "DUNG / NGOI YEN";
      Serial.println(
          "🔇 [Lệnh Bác sĩ qua ESP chính] Đã tắt còi báo động từ xa!");
      sendFallAlertToMaster(false);
    } else if (strstr(cmdBuf, "BUZZER_ON") != nullptr) {
      batCoiBuzzer();
    }
  }

  if (!masterPaired && (millis() - lastRescanAttempt >= 3000)) {
    scanForMasterChannel();
  }

  if (masterPaired && fall_pending_sync && is_fallen &&
      (millis() - lastFallRetryMs >= 250)) {
    sendFallAlertToMaster(true);
  }
}

// ================= SETUP =================
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println(
      "\n=============================================================");
  Serial.println(
      "  KHỞI ĐỘNG ĐAI LƯNG IoT (ESP PHỤ -> ESP-NOW -> ESP CHÍNH)  ");
  Serial.println(
      "=============================================================");

  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  digitalWrite(LED_PIN, LOW);

  // 1. Khởi tạo MPU6050 (Software I2C chống treo bus)
  autoDetectMPU();

  // Bíp 1 tiếng ngắn báo phần cứng sẵn sàng
  digitalWrite(BUZZER_PIN, HIGH);
  delay(80);
  digitalWrite(BUZZER_PIN, LOW);
  for (int i = 0; i < HIST_SIZE; i++)
    a_hist[i] = 9.8;

  // 2. Khởi tạo ESP-NOW và tự động ghép nối ESP chính (Mạch đầu giường)
  initEspNowSlave();

  Serial.println("✅ Đai lưng IoT (ESP phụ) đã sẵn sàng giám sát!");
}

// ================= LOOP =================
void loop() {
  // 1. Xử lý ACK, lệnh tắt còi và tự dò lại ESP chính qua ESP-NOW
  serviceEspNowSlave();

  // 2. Tự phục hồi nhanh trên cặp chân chính (22/21) nếu MPU6050 bị treo I2C
  if (!mpu_connected) {
    publishBeltHealth("ERROR", "MPU6050_DISCONNECTED",
                      "Mat ket noi / treo bus I2C cam bien MPU6050",
                      last_reported_mpu_ok);
    last_reported_mpu_ok = false;
    static unsigned long last_scan = 0;
    if (millis() - last_scan >= 500) {
      last_scan = millis();
      if (reinitPrimaryMPU()) {
        publishBeltHealth("OK", "NONE", "MPU6050 da phuc hoi ket noi", true);
        last_reported_mpu_ok = true;
      }
    }
    capNhatCoiBuzzer();
    delay(20);
    return;
  }

  uint8_t raw_buf[14];
  if (!mpuReadBytes(mpu_addr, 0x3B, raw_buf, 14)) {
    i2c_fail_count++;
    if (i2c_fail_count >= 8) {
      i2c_fail_count = 0;
      mpu_connected = false;
      publishBeltHealth("ERROR", "MPU6050_I2C_FAIL",
                        "Loi doc thanh ghi I2C MPU6050 8 lan lien tiep", true);
      last_reported_mpu_ok = false;
    }
    capNhatCoiBuzzer();
    delay(15);
    return;
  }

  i2c_fail_count = 0;

  int16_t raw_ax = (int16_t)((raw_buf[0] << 8) | raw_buf[1]);
  int16_t raw_ay = (int16_t)((raw_buf[2] << 8) | raw_buf[3]);
  int16_t raw_az = (int16_t)((raw_buf[4] << 8) | raw_buf[5]);
  int16_t raw_temp = (int16_t)((raw_buf[6] << 8) | raw_buf[7]);
  int16_t raw_gx = (int16_t)((raw_buf[8] << 8) | raw_buf[9]);
  int16_t raw_gy = (int16_t)((raw_buf[10] << 8) | raw_buf[11]);
  int16_t raw_gz = (int16_t)((raw_buf[12] << 8) | raw_buf[13]);

  if ((raw_ax == 0 && raw_ay == 0 && raw_az == 0 && raw_gx == 0 &&
       raw_gy == 0 && raw_gz == 0) ||
      raw_temp == -1) {
    initAndConfigMPU(sda_pin, scl_pin, mpu_addr);
    capNhatCoiBuzzer();
    delay(15);
    return;
  }

  float ax = (raw_ax / accel_lsb_per_g) * 9.80665;
  float ay = (raw_ay / accel_lsb_per_g) * 9.80665;
  float az = (raw_az / accel_lsb_per_g) * 9.80665;
  float gx = raw_gx / gyro_lsb_per_deg;
  float gy = raw_gy / gyro_lsb_per_deg;
  float gz = raw_gz / gyro_lsb_per_deg;

  float total_a = sqrt(ax * ax + ay * ay + az * az);
  float total_g = sqrt(gx * gx + gy * gy + gz * gz);

  // Lọc bỏ mẫu nhiễu I2C bất thường (ví dụ mẫu 0.14G = 1.37 m/s2 do sụt bit
  // I2C)
  if (total_a < 3.5 || total_a > 78.0 || total_g > 1500.0) {
    consecutive_noise_samples++;
    if (consecutive_noise_samples == 15) {
      publishBeltHealth("WARNING", "MPU6050_NOISE",
                        "Nhieu du lieu I2C bat thuong tu MPU6050", true);
    }
    capNhatCoiBuzzer();
    delay(5);
    return;
  }
  consecutive_noise_samples = 0;
  publishBeltHealth("OK", "NONE", "MPU6050 hoat dong binh thuong",
                    !last_reported_mpu_ok);
  last_reported_mpu_ok = true;

  // Sau khi ESP chính đã xác nhận nhận cảnh báo và còi tại chỗ đã ngừng (6s),
  // tự mở khóa cờ is_fallen trên đai để tránh kẹt chết khi rớt gói BUZZER_OFF
  // hoặc restart server (Web vẫn giữ cảnh báo đỏ + camera + bounding box cho
  // tới khi Bác sĩ bấm Tắt còi)
  if (is_fallen && !fall_pending_sync &&
      (millis() - fall_trigger_time >= 6000)) {
    is_fallen = false;
    peak_acc = 0.0;
    peak_gyro = 0.0;
    tatCoiBuzzer();
    current_stable_status = "DUNG / NGOI YEN";
    Serial.println("🔓 [Đai lưng] Đã mở khóa sẵn sàng phát hiện cú té tiếp "
                   "theo (Web vẫn giữ cảnh báo tới khi tắt còi).");
  }

  live_total_a = total_a;

  // Tính toán góc nghiêng Euler (Tilt angle so với phương thẳng đứng)
  if (total_a > 0.1) {
    float cos_tilt = abs(az) / total_a;
    if (cos_tilt > 1.0)
      cos_tilt = 1.0;
    live_tilt_angle = acos(cos_tilt) * 57.2958; // Ra độ
  }

  if (total_a > peak_acc)
    peak_acc = total_a;
  if (total_g > peak_gyro)
    peak_gyro = total_g;
  float max_horiz = max(abs(ax), abs(ay));
  if (max_horiz > peak_lateral_acc)
    peak_lateral_acc = max_horiz;

  a_hist[hist_idx] = total_a;
  hist_idx = (hist_idx + 1) % HIST_SIZE;

  // Gom mẫu cho AI TinyML
  if (feature_ix < EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE) {
    features[feature_ix++] = ax;
    features[feature_ix++] = ay;
    features[feature_ix++] = az;
    features[feature_ix++] = gx;
    features[feature_ix++] = gy;
    features[feature_ix++] = gz;
  }

  sample_count++;

  if (sample_count >= 5) {
    sample_count = 0;

    float sum = 0.0;
    for (int i = 0; i < HIST_SIZE; i++)
      sum += a_hist[i];
    float mean = sum / (float)HIST_SIZE;
    float variance = 0.0;
    for (int i = 0; i < HIST_SIZE; i++) {
      float diff = a_hist[i] - mean;
      variance += diff * diff;
    }
    float std_dev = sqrt(variance / (float)HIST_SIZE);
    live_std_dev = std_dev;

    // Bộ lọc ngưỡng vật lý kết hợp TinyML
    bool physics_fall = (peak_acc > 26.0 || peak_gyro > 280.0);
    bool ai_assisted_fall =
        (ai_te_nga >= ai_threshold_cfg && peak_acc > 22.5 && peak_gyro > 140.0);

    if (physics_fall || ai_assisted_fall) {
      if (!is_fallen) {
        batCoiBuzzer();
        sendFallAlertToMaster(true);
      }
    }

    String display_status = "";

    if (is_fallen) {
      current_stable_status = "TE NGA NGUY HIEM";
      display_status = "🚨 TE NGA 🚨";
    } else {
      tatCoiBuzzer();

      if (std_dev >= 0.42) {
        walk_score += 3;
        if (rest_score > 0)
          rest_score -= 3;
        if (walk_score >= 12) {
          current_stable_status = "DANG DI BO";
          walk_score = 12;
        }
      } else {
        rest_score += 2;
        if (walk_score > 0)
          walk_score -= 2;
        if (rest_score >= 14) {
          current_stable_status = "DUNG / NGOI YEN";
          rest_score = 14;
        }
      }
      display_status = current_stable_status;
    }

    // In nhịp tim hệ thống định kỳ ra Serial & đẩy MQTT ngay khi đổi trạng thái
    // (Đứng/Ngồi <-> Đi bộ)
    bool status_changed = (display_status != last_status);
    if (status_changed || millis() - last_heartbeat_time >= 2000) {
      last_status = display_status;
      last_heartbeat_time = millis();

      Serial.printf("Trạng thái: [ %s ] | Gia tốc: %.1f m/s2 | Góc nghiêng: "
                    "%.1f deg | AI Ngã: %.2f\n",
                    display_status.c_str(), total_a, live_tilt_angle,
                    ai_te_nga);
    }

    // Đồng bộ về ESP chính (Trạm đầu giường) qua ESP-NOW khi đổi trạng thái
    // hoặc mỗi 0.8 giây
    if ((status_changed && !is_fallen) || millis() - last_mqtt_sync >= 800) {
      last_mqtt_sync = millis();
      if (fall_pending_sync && is_fallen) {
        sendFallAlertToMaster(true);
      } else if (!is_fallen) {
        sendFallAlertToMaster(false);
      }
    }

    peak_acc = 0.0;
    peak_gyro = 0.0;
    peak_lateral_acc = 0.0;
  }

  // Chạy suy luận AI TinyML khi đủ 50 mẫu (1 giây)
  if (feature_ix >= EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE) {
    signal_t signal;
    numpy::signal_from_buffer(features, EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE,
                              &signal);

    ei_impulse_result_t result = {0};
    EI_IMPULSE_ERROR r = run_classifier(&signal, &result, false);

    if (r == EI_IMPULSE_OK) {
      for (uint16_t i = 0; i < EI_CLASSIFIER_LABEL_COUNT; i++) {
        String lbl = String(result.classification[i].label);
        if (lbl == "te_nga") {
          ai_te_nga = result.classification[i].value;
        }
      }
    }
    feature_ix = 0;
  }

  capNhatCoiBuzzer();
  delay(17);
}
