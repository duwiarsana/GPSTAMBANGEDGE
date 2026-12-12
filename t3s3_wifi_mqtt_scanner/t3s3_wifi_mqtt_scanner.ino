/**
 * LILYGO T3-S3 (ESP32-S3) — Wi-Fi Channel Scanner & MQTT Binary ACK Field Tester
 *
 * Last Edited: 2026-12-08
 * Changelog:
 * - 2026-12-08: Mengunci daya pancar Wi-Fi maksimum WiFi.setTxPower(WIFI_POWER_19_5dBm) di setup().
 * - 2026-12-07: Rilis awal scanner Wi-Fi 2.4 GHz (CH/RSSI/BSSID) + tes MQTT Binary 66B ACK.
 * Fungsi:
 * 1. Memindai seluruh AP Wi-Fi 2.4 GHz (menampilkan Channel, RSSI, BSSID, Auth, SSID)
 *    termasuk memantau 3x NanoStation M2 (WIFI_GATEWAY_MINING_11, CH 1/6/11) & EXCA*_DATA.
 * 2. Menjalankan tes end-to-end: Konek ke AP Gateway terkuat (>= -86 dBm) -> Konek MQTT ->
 *    Publish 1 paket TelemetryPacketBinary (66 byte, src="T3TEST") -> Ukur waktu ACK (RTT ms).
 * 3. Menampilkan hasil live di OLED 0.96" SSD1306 (SDA=18, SCL=17) & Serial Monitor (115200).
 *
 * Kontrol Tombol BOOT (GPIO 0):
 * - Tekan singkat (<1s) : Ganti tampilan OLED (Page 1: Wi-Fi Scanner <-> Page 2: Gateway & MQTT ACK)
 * - Tahan (>=1.5s)      : Paksa jalankan tes MQTT ACK sekarang juga
 */

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#include "gps_binary_protocol.h"

// ================= PIN HARDWARE LILYGO T3-S3 =================
#define OLED_SDA 18
#define OLED_SCL 17
#define OLED_WIDTH 128
#define OLED_HEIGHT 64
#define OLED_ADDR 0x3C

#define PIN_BTN_BOOT 0
#define PIN_LED 37 // Onboard LED LilyGO T3-S3 V1.2

// ================= KONFIGURASI JARINGAN & MQTT =================
struct WifiCredential {
  const char *ssid;
  const char *pass;
};

WifiCredential wifiList[] = {
    {"WIFI_GATEWAY_MINING_11", "46448951"},
    {"HOTSPOT_DT_KEAMANAN", "46448951"},
};
const int wifiCount = sizeof(wifiList) / sizeof(wifiList[0]);

const char *MQTT_SERVER = "34.101.180.48";
const uint16_t MQTT_PORT = 1883;
const char *MQTT_USER = "kutai";
const char *MQTT_PASS = "79750d76450466d56b9f44926f38614a3846bdbf";
const char *MQTT_BINARY_TOPIC = "kutai/fleet/binary";

// Identitas khusus alat ukur agar tidak bentrok dengan unit DT/EXCA produksi
const char *TEST_UNIT_ID = "T3TEST";
const uint64_t TEST_IMEI = 999999999999999ULL;

// Ambang & interval uji (selaras dengan GPSTAMBANGV2)
constexpr int MIN_GATEWAY_RSSI = -86;
constexpr unsigned long SCAN_INTERVAL_MS = 4000;
constexpr unsigned long ACK_TEST_INTERVAL_MS = 15000;
constexpr unsigned long WIFI_CONNECT_TIMEOUT_MS = 6000;
constexpr unsigned long MQTT_ACK_TIMEOUT_MS = 3000;

// ================= OBJEK & STATE =================
Adafruit_SSD1306 display(OLED_WIDTH, OLED_HEIGHT, &Wire, -1);
bool oledReady = false;

WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);

struct ScannedAp {
  String ssid;
  int32_t rssi;
  int32_t channel;
  uint8_t bssid[6];
  wifi_auth_mode_t auth;
  bool isGateway;
  bool isExca;
  int gatewayIdx;
};

constexpr int MAX_APS = 32;
ScannedAp apList[MAX_APS];
int apCount = 0;
int gwCount = 0;
int excaCount = 0;

// State MQTT ACK
String expectedAckId = "";
volatile bool ackReceived = false;
uint32_t testSeq = 0;
uint32_t ackOkCount = 0;
uint32_t ackFailCount = 0;

// Hasil tes terakhir
struct LastTestResult {
  bool valid = false;
  bool wifiOk = false;
  bool mqttOk = false;
  bool ackOk = false;
  String ssid = "-";
  String bssidShort = "--:--:--";
  int32_t channel = 0;
  int32_t rssi = 0;
  uint32_t wifiMs = 0;
  uint32_t ackMs = 0;
  String statusText = "BELUM TES";
} lastTest;

// UI & Timer
uint8_t uiPage = 0; // 0 = Wi-Fi Scanner, 1 = Gateway & MQTT ACK
unsigned long lastScanMs = 0;
unsigned long lastAckTestMs = 0;
bool btnDown = false;
unsigned long btnDownMs = 0;
bool longPressHandled = false;

// ================= HELPER =================
const char *authModeStr(wifi_auth_mode_t m) {
  switch (m) {
  case WIFI_AUTH_OPEN: return "OPEN";
  case WIFI_AUTH_WEP: return "WEP";
  case WIFI_AUTH_WPA_PSK: return "WPA";
  case WIFI_AUTH_WPA2_PSK: return "WPA2";
  case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/2";
  case WIFI_AUTH_WPA3_PSK: return "WPA3";
  case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/3";
  default: return "OTHER";
  }
}

String formatBssid(const uint8_t b[6]) {
  char buf[18];
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
           b[0], b[1], b[2], b[3], b[4], b[5]);
  return String(buf);
}

String formatBssidShort(const uint8_t b[6]) {
  char buf[9];
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X", b[3], b[4], b[5]);
  return String(buf);
}

int findGatewayCredIndex(const String &ssid) {
  for (int i = 0; i < wifiCount; ++i) {
    if (ssid == wifiList[i].ssid) return i;
  }
  return -1;
}

bool isExcaSsid(const String &ssid) {
  return ssid.startsWith("EXCA") && ssid.endsWith("_DATA");
}

// ================= OLED RENDER =================
void drawOledStatus(const char *title, const char *line1, const char *line2 = "") {
  if (!oledReady) return;
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println(title);
  display.drawLine(0, 10, 127, 10, SSD1306_WHITE);
  display.setCursor(0, 18);
  display.println(line1);
  if (line2 && line2[0]) {
    display.setCursor(0, 34);
    display.println(line2);
  }
  display.display();
}

void renderOled() {
  if (!oledReady) return;
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);

  if (uiPage == 0) {
    // PAGE 1: Wi-Fi Channel Scanner
    display.setCursor(0, 0);
    display.printf("SCAN:%2d GW:%d EX:%d", apCount, gwCount, excaCount);
    display.drawLine(0, 9, 127, 9, SSD1306_WHITE);

    if (apCount == 0) {
      display.setCursor(0, 24);
      display.println("Tidak ada AP 2.4GHz");
    } else {
      int shown = min(apCount, 5);
      for (int i = 0; i < shown; ++i) {
        display.setCursor(0, 12 + i * 10);
        char tag = apList[i].isGateway ? '*' : (apList[i].isExca ? 'E' : ' ');
        String name = apList[i].ssid.substring(0, 11);
        display.printf("%cC%02d %3d %s", tag, (int)apList[i].channel,
                       (int)apList[i].rssi, name.c_str());
      }
    }
  } else {
    // PAGE 2: Gateway & MQTT ACK Tester
    display.setCursor(0, 0);
    display.printf("MQTT ACK  OK:%u/%u", ackOkCount, ackOkCount + ackFailCount);
    display.drawLine(0, 9, 127, 9, SSD1306_WHITE);

    if (!lastTest.valid) {
      display.setCursor(0, 16);
      display.println("Menunggu tes ACK...");
      display.setCursor(0, 32);
      display.println("Tahan BOOT 1.5s utk");
      display.setCursor(0, 44);
      display.println("tes sekarang.");
    } else {
      display.setCursor(0, 12);
      display.printf("CH%02d %d dBm %s", (int)lastTest.channel,
                     (int)lastTest.rssi, lastTest.bssidShort.c_str());
      display.setCursor(0, 24);
      display.printf("WiFi: %s (%ums)", lastTest.wifiOk ? "OK" : "FAIL",
                     lastTest.wifiMs);
      display.setCursor(0, 36);
      display.printf("ACK : %s", lastTest.statusText.c_str());
      display.setCursor(0, 48);
      if (lastTest.ackOk) {
        display.printf("RTT : %u ms", lastTest.ackMs);
      } else {
        display.printf("GW Terdeteksi: %d AP", gwCount);
      }
    }
  }

  display.display();
}

// ================= WI-FI SCANNER =================
void runWifiScan() {
  Serial.println("\n================ WI-FI 2.4GHz SCAN ================");
  int n = WiFi.scanNetworks(false, true); // sync scan, include hidden
  apCount = 0;
  gwCount = 0;
  excaCount = 0;

  if (n <= 0) {
    Serial.println("⚠️ Tidak ada AP ditemukan.");
    WiFi.scanDelete();
    renderOled();
    return;
  }

  int count = min(n, MAX_APS);
  for (int i = 0; i < count; ++i) {
    ScannedAp &ap = apList[apCount];
    ap.ssid = WiFi.SSID(i);
    ap.rssi = WiFi.RSSI(i);
    ap.channel = WiFi.channel(i);
    ap.auth = WiFi.encryptionType(i);
    uint8_t *b = WiFi.BSSID(i);
    if (b) memcpy(ap.bssid, b, 6);
    else memset(ap.bssid, 0, 6);

    ap.gatewayIdx = findGatewayCredIndex(ap.ssid);
    ap.isGateway = (ap.gatewayIdx >= 0);
    ap.isExca = isExcaSsid(ap.ssid);
    if (ap.isGateway) gwCount++;
    if (ap.isExca) excaCount++;
    apCount++;
  }
  WiFi.scanDelete();

  // Urutkan berdasarkan RSSI terkuat
  for (int i = 0; i < apCount - 1; ++i) {
    for (int j = i + 1; j < apCount; ++j) {
      if (apList[j].rssi > apList[i].rssi) {
        ScannedAp tmp = apList[i];
        apList[i] = apList[j];
        apList[j] = tmp;
      }
    }
  }

  Serial.printf("Ditemukan %d AP (Gateway: %d, EXCA: %d)\n", apCount, gwCount, excaCount);
  Serial.println("No | CH | RSSI  | BSSID             | Auth   | Tag  | SSID");
  Serial.println("---+----+-------+-------------------+--------+------+------------------------");
  for (int i = 0; i < apCount; ++i) {
    const char *tag = apList[i].isGateway ? "GW  " : (apList[i].isExca ? "EXCA" : "    ");
    Serial.printf("%2d | %2d | %4d  | %s | %-6s | %s | %s\n",
                  i + 1, (int)apList[i].channel, (int)apList[i].rssi,
                  formatBssid(apList[i].bssid).c_str(),
                  authModeStr(apList[i].auth), tag, apList[i].ssid.c_str());
  }

  renderOled();
}

// ================= MQTT ACK TESTER =================
void mqttCallback(char *topic, byte *payload, unsigned int length) {
  String msg;
  msg.reserve(length + 1);
  for (unsigned int i = 0; i < length; ++i) msg += (char)payload[i];
  msg.trim();

  StaticJsonDocument<256> doc;
  if (deserializeJson(doc, msg) == DeserializationError::Ok) {
    const char *id = doc["id"] | "";
    const char *st = doc["status"] | "";
    if (String(st) == "ok" && expectedAckId.length() > 0 && expectedAckId == id) {
      ackReceived = true;
    }
  }
}

void runMqttAckTest() {
  // Cari AP Gateway terkuat dari hasil scan terakhir
  int bestIdx = -1;
  for (int i = 0; i < apCount; ++i) {
    if (apList[i].isGateway && apList[i].rssi >= MIN_GATEWAY_RSSI) {
      bestIdx = i; // apList sudah terurut RSSI terkuat
      break;
    }
  }

  lastTest.valid = true;
  lastTest.wifiOk = false;
  lastTest.mqttOk = false;
  lastTest.ackOk = false;
  lastTest.wifiMs = 0;
  lastTest.ackMs = 0;

  if (bestIdx < 0) {
    lastTest.ssid = "-";
    lastTest.bssidShort = "--:--:--";
    lastTest.channel = 0;
    lastTest.rssi = 0;
    lastTest.statusText = "NO GW (>=-86)";
    Serial.println("⚠️ [ACK TEST] Tidak ada AP Gateway dengan RSSI >= -86 dBm.");
    renderOled();
    return;
  }

  const ScannedAp &target = apList[bestIdx];
  lastTest.ssid = target.ssid;
  lastTest.bssidShort = formatBssidShort(target.bssid);
  lastTest.channel = target.channel;
  lastTest.rssi = target.rssi;

  Serial.printf("\n🚀 [ACK TEST] Konek ke %s | CH=%d | RSSI=%d dBm | BSSID=%s\n",
                target.ssid.c_str(), (int)target.channel, (int)target.rssi,
                formatBssid(target.bssid).c_str());

  char line1[32], line2[32];
  snprintf(line1, sizeof(line1), "CH%02d %d dBm", (int)target.channel, (int)target.rssi);
  snprintf(line2, sizeof(line2), "BSSID %s", lastTest.bssidShort.c_str());
  drawOledStatus("TESTING WIFI...", line1, line2);

  digitalWrite(PIN_LED, HIGH);
  WiFi.disconnect(false, false);
  delay(50);
  WiFi.setSleep(false);

  unsigned long tWifiStart = millis();
  WiFi.begin(wifiList[target.gatewayIdx].ssid, wifiList[target.gatewayIdx].pass,
             target.channel, target.bssid);

  while (WiFi.status() != WL_CONNECTED &&
         millis() - tWifiStart < WIFI_CONNECT_TIMEOUT_MS) {
    delay(20);
  }
  lastTest.wifiMs = millis() - tWifiStart;

  if (WiFi.status() != WL_CONNECTED) {
    lastTest.statusText = "WIFI TIMEOUT";
    ackFailCount++;
    Serial.printf("❌ [ACK TEST] Wi-Fi gagal konek (%u ms)\n", lastTest.wifiMs);
    WiFi.disconnect(false, false);
    digitalWrite(PIN_LED, LOW);
    renderOled();
    return;
  }

  lastTest.wifiOk = true;
  lastTest.rssi = WiFi.RSSI();
  Serial.printf("✅ Wi-Fi OK (%u ms) | IP=%s | Live RSSI=%d dBm\n",
                lastTest.wifiMs, WiFi.localIP().toString().c_str(), (int)lastTest.rssi);

  drawOledStatus("TESTING MQTT ACK...", line1, WiFi.localIP().toString().c_str());

  mqtt.setServer(MQTT_SERVER, MQTT_PORT);
  mqtt.setBufferSize(1024);
  mqtt.setSocketTimeout(3);
  mqtt.setCallback(mqttCallback);

  String clientId = String(TEST_UNIT_ID) + "-" + String((uint32_t)(ESP.getEfuseMac() & 0xFFFF), HEX);
  if (!mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASS)) {
    lastTest.statusText = "MQTT FAIL (" + String(mqtt.state()) + ")";
    ackFailCount++;
    Serial.printf("❌ [ACK TEST] MQTT connect gagal, rc=%d\n", mqtt.state());
    WiFi.disconnect(false, false);
    digitalWrite(PIN_LED, LOW);
    renderOled();
    return;
  }

  lastTest.mqttOk = true;
  String ackTopic = "kutai/fleet/ack_binary/" + String(TEST_UNIT_ID);
  mqtt.subscribe(ackTopic.c_str());

  // Bentuk paket binary 66-byte valid sesuai protokol V2
  testSeq++;
  TelemetryPacketBinary pkt;
  initBinaryPacket(pkt, TEST_UNIT_ID, testSeq);
  pkt.imei = TEST_IMEI;
  pkt.timestamp = 1796650000UL + (millis() / 1000);
  pkt.lat_x1e7 = -7388810;   // dummy koordinat tambang
  pkt.lon_x1e7 = 1171301520;
  pkt.bat_mv = 24000;
  pkt.ignition = 1;
  pkt.flags = 0x01;
  finalizeBinaryPacket(pkt);

  expectedAckId = getPacketUID(pkt);
  ackReceived = false;

  unsigned long tPubStart = millis();
  bool pubOk = mqtt.publish(MQTT_BINARY_TOPIC, (const uint8_t *)&pkt, sizeof(pkt));
  if (!pubOk) {
    lastTest.statusText = "PUB ERROR";
    ackFailCount++;
    Serial.println("❌ [ACK TEST] Publish MQTT gagal.");
  } else {
    Serial.printf("📤 Sent 66B test packet UID=%s, menunggu ACK di %s...\n",
                  expectedAckId.c_str(), ackTopic.c_str());
    while (millis() - tPubStart < MQTT_ACK_TIMEOUT_MS) {
      mqtt.loop();
      if (ackReceived) break;
      delay(5);
    }
    lastTest.ackMs = millis() - tPubStart;
    if (ackReceived) {
      lastTest.ackOk = true;
      lastTest.statusText = "OK " + String(lastTest.ackMs) + "ms";
      ackOkCount++;
      Serial.printf("🎉 [ACK TEST] ACK DITERIMA! RTT=%u ms (OK=%u, FAIL=%u)\n",
                    lastTest.ackMs, ackOkCount, ackFailCount);
    } else {
      lastTest.statusText = "ACK TIMEOUT";
      ackFailCount++;
      Serial.printf("⏱️ [ACK TEST] ACK TIMEOUT (>%lu ms) (OK=%u, FAIL=%u)\n",
                    MQTT_ACK_TIMEOUT_MS, ackOkCount, ackFailCount);
    }
  }

  expectedAckId = "";
  mqtt.disconnect();
  wifiClient.stop();
  // Disconnect agar scan berikutnya selalu fresh & bisa uji roaming antar 3 AP
  WiFi.disconnect(false, false);
  digitalWrite(PIN_LED, LOW);
  renderOled();
}

// ================= BUTTON HANDLER =================
void handleButton() {
  bool pressed = (digitalRead(PIN_BTN_BOOT) == LOW);
  if (pressed && !btnDown) {
    btnDown = true;
    btnDownMs = millis();
    longPressHandled = false;
  } else if (pressed && btnDown && !longPressHandled) {
    if (millis() - btnDownMs >= 1500) {
      longPressHandled = true;
      uiPage = 1;
      runWifiScan();
      runMqttAckTest();
      lastScanMs = millis();
      lastAckTestMs = millis();
    }
  } else if (!pressed && btnDown) {
    if (!longPressHandled && millis() - btnDownMs >= 40) {
      uiPage = (uiPage + 1) % 2;
      renderOled();
    }
    btnDown = false;
  }
}

// ================= SETUP & LOOP =================
void setup() {
  Serial.begin(115200);
  delay(800);

  pinMode(PIN_BTN_BOOT, INPUT_PULLUP);
  pinMode(PIN_LED, OUTPUT);
  digitalWrite(PIN_LED, LOW);

  Wire.begin(OLED_SDA, OLED_SCL);
  if (display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    oledReady = true;
    drawOledStatus("T3-S3 FIELD TESTER", "WiFi CH Scanner +", "MQTT 66B ACK Test");
  } else {
    Serial.println("⚠️ OLED SSD1306 tidak terdeteksi di 0x3C (lanjut via Serial Monitor).");
  }

  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  WiFi.setAutoReconnect(false);
  WiFi.setSleep(false);
  WiFi.disconnect(true, false);
  delay(200);

  Serial.println("====================================================");
  Serial.println("  LILYGO T3-S3 Wi-Fi Channel & MQTT ACK Tester");
  Serial.println("  Tekan BOOT (<1s): Ganti halaman OLED");
  Serial.println("  Tahan BOOT (1.5s): Paksa tes MQTT ACK sekarang");
  Serial.println("====================================================");

  runWifiScan();
  lastScanMs = millis();
  lastAckTestMs = millis() - ACK_TEST_INTERVAL_MS + 2000; // Tes ACK pertama 2 detik setelah boot
}

void loop() {
  handleButton();

  unsigned long now = millis();
  if (now - lastScanMs >= SCAN_INTERVAL_MS) {
    lastScanMs = now;
    runWifiScan();
  }

  if (now - lastAckTestMs >= ACK_TEST_INTERVAL_MS) {
    lastAckTestMs = now;
    if (gwCount > 0) {
      runMqttAckTest();
    }
  }

  delay(10);
}
