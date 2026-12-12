/**
 * EXCAVATOR BINARY EDITION - 64-Byte Ultra High-Performance Firmware
 *
 * Features:
 * 1. 64-Byte Fixed-Size Raw Binary Telemetry Storage (85% storage & bandwidth
 * saving)
 * 2. Persistent Fast WiFi Connect via NVS Preferences (<500ms) with Smart Scan
 * Fallback
 * 3. Simultaneous AP (EXCA01_DATA) + STA (Internet Gateway)
 * 4. Blazing Fast P2P TCP Binary Streaming to Dump Trucks (640KB per 10k data)
 * 5. Direct 64-Byte Binary MQTT Ingestion
 * 6. SD Card Self-Healing & Hot-Plug Auto Re-mount
 * 7. SoftAP P2P Always-Responsive (WiFi.setSleep(false) 24/7)
 * 8. Zero Heap Fragmentation (No Dynamic JSON allocations during logging)
 *
 * Last Edited: 2026-12-08
 * Changelog (2026-12-07 / 2026-12-08):
 * - Menonaktifkan WiFi modem-sleep (WiFi.setSleep(false)) di setup & loop agar SoftAP P2P
 *   tetap responsif 24/7 saat DT mendekat walaupun unit sedang IDLE.
 * - Optimasi roaming STA (network_policy.h / network_wifi.h): fast-connect 1200ms, min RSSI -86 dBm,
 *   dan fallback scan otomatis jika fast-connect mendarat di RSSI < -85 dBm.
 * - Perbaikan kedip LED Config Portal pada pin tunggal GPIO 13.
 * - Sequence lease (16 record) untuk mengurangi overhead write SD tanpa kurangi crash-safety.
 * - Kompatibilitas SHA-256 OTA untuk ESP32 Arduino Core 4.0.0 (PSA Crypto) & 2.x/3.x.
 * - Kunci daya pancar Wi-Fi maksimum WiFi.setTxPower(WIFI_POWER_19_5dBm) di setup().
 */

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <SD.h>
#include <SPI.h>
#include <WiFi.h>
#include <esp_task_wdt.h>

#include "gps_binary_protocol.h"
#include "network_io.h"
#include <esp_wifi.h>
#include "p2p_transfer_checks.h"

#include <DNSServer.h>
#include <WebServer.h>
#include <Update.h>
#define GPS_OTA_DEVICE_ROLE 1
#include "ota_portal.h"
#include "ota_browser_script.h"


// ================= PIN CONFIGURATION =================
#define PIN_BOOT_BTN 0 // Tombol BOOT pada ESP32 (Active LOW)
#define RXD2 16
#define TXD2 17
#define SD_CS 5

#define LED_REC 13
#define LED_LOG 13
#define LED_TRANSFER 13

// ================= WATCHDOG & MEMORY =================
#define WDT_TIMEOUT_SEC 30
#define HEAP_MIN_BYTES 20000

// ================= UART GPS =================
#define GPS_BAUD 115200

// ================= ID DEVICE & AP CONFIGURATION (NVS Dynamic) =================
#define DEFAULT_EXCA_ID "EXCACONFIG"
char EXCA_ID[16] = DEFAULT_EXCA_ID;
char AP_SSID[32] = "EXCACONFIG_DATA";
const char *AP_PASS = "12345678";
WiFiServer server(5000);


// ================= INTERNET WIFI & MQTT =================
struct WifiCredential {
  const char *ssid;
  const char *pass;
};

WifiCredential wifiList[] = {{"WIFI_GATEWAY_MINING_11", "46448951"},
                             {"HOTSPOT_DT_KEAMANAN", "46448951"}};
const int wifiCount = sizeof(wifiList) / sizeof(wifiList[0]);

const char *MQTT_SERVER = "34.101.180.48";
const uint16_t MQTT_PORT = 1883;
const char *MQTT_USER = "kutai";
const char *MQTT_PASS = "79750d76450466d56b9f44926f38614a3846bdbf";
const char *MQTT_BINARY_TOPIC = "kutai/fleet/binary";

#include "cooperative_mqtt_client.h"
CooperativeMqttClient espClient;
PubSubClient mqtt(espClient);

// MQTT ACK State
String ackTopic = "";
volatile bool ackReceived = false;
String lastAckMsgId = "";

// ================= PERSISTENT FAST WIFI (NVS) =================
struct WifiCache {
  bool valid;
  int index;
  uint8_t channel;
  uint8_t bssid[6];
};

// ================= FILE PATHS =================
const char *LOG_FILE_BIN = "/gps_log.bin";
const char *MQTT_OFFSET_FILE = "/mqtt_offset.txt";
const char *DT_OFFSET_FILE = "/dt_offset.txt";
const char *SEQ_FILE = "/seq.txt";
const char *COMPACT_TEMP_FILE = "/tmp_compact.bin";

// ================= BUFFER & PARSER =================
#define BUF_SIZE 4096
char buf[BUF_SIZE];
int bufLen = 0;
int brace = 0;
bool collecting = false;
unsigned long startJson = 0;

// ================= STATE VARIABLES =================
constexpr uint32_t SEQ_PERSIST_LEASE = 16;
bool busy = false;
uint32_t seq = 0;
uint32_t seqPersisted = 0;

unsigned long ledLogTimer = 0;
const unsigned long INTERNET_INTERVAL = 10000;

const int MAX_UPLOAD_CHUNK_RECORDS =
    100; // 100 binary records = 6.4 KB per batch!
const unsigned long COMPACT_INTERVAL = 1800000;
unsigned long lastCompact = 0;

// ================= HARDWARE HEALTH & RECOVERY =================
int sdErrorCount = 0;
bool sdReady = false;

// ================= IGNITION STATE MACHINE =================
enum RecordState { REC_IDLE, REC_ACTIVE, REC_COOLDOWN };
RecordState recordState = REC_IDLE;
unsigned long ignOffTime = 0;
const unsigned long IGN_COOLDOWN_MS = 30000;
uint32_t statLogged = 0;
uint32_t statMqttSent = 0;
uint32_t statChunksUploaded = 0;

// LED Blink
unsigned long ledRecLastToggle = 0;
bool ledRecOn = false;

NetworkRetry internetRetry;
bool networkSwitching = false;
bool isInternetWifi();
void serviceNetworkWait();

// Forward Declarations
void handleGPS();
bool publishBinaryWithAck(const TelemetryPacketBinary &pkt, int maxRetry = 2);

// ================= DEBUG LOGGER =================
void logMsg(String s) {
  Serial.print("[");
  Serial.print(millis());
  Serial.print("] ");
  Serial.println(s);
}

#include "sd_safe_storage.h"
#include "relay_offset_storage.h"

// ================= FILE HELPERS =================
void storageFault(const char *operation) {
  sdReady = false;
  sdErrorCount++;
  logMsg("❌ SD blocked: " + String(operation));
}

uint32_t readUint(const char *path, uint32_t def = 0) {
  if (!storageRecoverUint(path)) { storageFault(path); return def; }
  if (!SD.exists(path)) return def;
  uint32_t value;
  if (!storageReadUint(path, value)) { storageFault(path); return def; }
  return value;
}

bool writeUint(const char *path, uint32_t v) {
  if (!sdReady) return false;
  if (!storageWriteUint(path, v)) { storageFault(path); return false; }
  return true;
}

bool ensureUintFile(const char *path, uint32_t defaultVal = 0) {
  if (!storageEnsureUint(path, defaultVal)) { storageFault(path); return false; }
  return true;
}

// ================= STORAGE INIT & RECOVERY =================
bool initSD() {
  SD.end();
  delay(50);
  if (!SD.begin(SD_CS)) {
    logMsg("❌ SD Init FAIL (Periksa Micro SD)");
    sdReady = false;
    return false;
  }

  sdReady = false;
  if (!recoverRelayOffset() || !storageRecoverCompaction() ||
      !ensureUintFile(MQTT_OFFSET_FILE) || !ensureUintFile(DT_OFFSET_FILE) ||
      !storageRepairTail(LOG_FILE_BIN) ||
      !storageCleanupCompactionWork(LOG_FILE_BIN, COMPACT_TEMP_FILE) ||
      !storageEnsureSequence(SEQ_FILE, LOG_FILE_BIN)) {
    storageFault("init/recovery");
    return false;
  }

  if (!storageReadUint(SEQ_FILE, seq)) { storageFault("sequence recovery"); return false; }
  seqPersisted = seq;
  sdErrorCount = 0;
  sdReady = true;
  logMsg("✅ SD READY [BINARY MODE], seq=" + String(seq));
  return true;
}

void checkSDHealth() {
  if (sdErrorCount >= 3 || !sdReady) {
    logMsg("🔄 [Self-Healing] Mencoba re-mount Micro SD...");
    if (initSD()) {
      logMsg("✨ Micro SD berhasil dipulihkan!");
    } else {
      sdErrorCount = 3;
    }
  }
}

// A record is successful only after exact length and read-back verification.
bool appendBinaryRecord(const TelemetryPacketBinary &pkt) {
  if (!sdReady) return false;
  if (!storageAppendPacket(LOG_FILE_BIN, pkt)) {
    storageFault("append GPS record");
    return false;
  }
  sdErrorCount = 0;
  return true;
}

// ================= NVS DEVICE ID CONFIG =================
void updateAPSSID() {
  snprintf(AP_SSID, sizeof(AP_SSID), "%s_DATA", EXCA_ID);
}

void loadDeviceID() {
  Preferences p;
  if (p.begin("device_cfg", true)) {
    String savedId = p.getString("unit_id", DEFAULT_EXCA_ID);
    savedId.trim();
    if (savedId.length() > 0 && savedId.length() < sizeof(EXCA_ID)) {
      strncpy(EXCA_ID, savedId.c_str(), sizeof(EXCA_ID) - 1);
      EXCA_ID[sizeof(EXCA_ID) - 1] = '\0';
    }
    p.end();
  }
  updateAPSSID();
}

void saveDeviceID(const String &newId) {
  String clean = newId;
  clean.trim();
  clean.toUpperCase();
  if (clean.length() == 0 || clean.length() >= sizeof(EXCA_ID)) return;

  Preferences p;
  if (p.begin("device_cfg", false)) {
    p.putString("unit_id", clean);
    p.end();
    strncpy(EXCA_ID, clean.c_str(), sizeof(EXCA_ID) - 1);
    EXCA_ID[sizeof(EXCA_ID) - 1] = '\0';
    updateAPSSID();
    logMsg("💾 Unit ID updated in NVS: " + String(EXCA_ID));
  }
}

// ================= WEB CONFIG PORTAL (CAPTIVE PORTAL) =================
WebServer configServer(80);
DNSServer dnsServer;

void handlePortalRoot() {
  otaPortalTouch();
  String html = F("<!DOCTYPE html><html><head><meta charset='UTF-8'><meta name='viewport' content='width=device-width,initial-scale=1.0'>"
                  "<title>Setting & OTA Excavator</title>"
                  "<style>"
                  "body{font-family:sans-serif;background:#0f172a;color:#f8fafc;padding:16px;text-align:center;}"
                  ".box{background:#1e293b;border-radius:12px;padding:20px;max-width:380px;margin:auto;box-shadow:0 4px 20px rgba(0,0,0,0.4);}"
                  "h2{margin-bottom:4px;color:#f59e0b;font-size:19px;}"
                  "p{font-size:12px;color:#94a3b8;margin-bottom:16px;}"
                  ".cur{background:#334155;padding:8px 12px;border-radius:8px;font-weight:bold;margin-bottom:16px;font-size:15px;color:#f59e0b;}"
                  ".card{background:#0f172a;border:1px solid #334155;border-radius:8px;padding:14px;margin-bottom:14px;text-align:left;}"
                  ".card-title{font-size:12px;font-weight:bold;color:#cbd5e1;margin-bottom:8px;text-transform:uppercase;}"
                  "input[type=text]{width:100%;box-sizing:border-box;padding:10px;border-radius:6px;border:1px solid #475569;background:#1e293b;color:#fff;font-size:15px;text-transform:uppercase;text-align:center;font-weight:bold;margin-bottom:12px;}"
                  "input[type=file]{width:100%;box-sizing:border-box;padding:8px;border-radius:6px;border:1px dashed #475569;background:#1e293b;color:#94a3b8;font-size:12px;margin-bottom:12px;}"
                  "button{width:100%;padding:11px;border:none;border-radius:6px;font-size:14px;font-weight:bold;cursor:pointer;transition:0.2s;}"
                  ".btn-amber{background:#d97706;color:#fff;}.btn-amber:hover{background:#b45309;}"
                  ".btn-green{background:#10b981;color:#fff;}.btn-green:hover{background:#059669;}"
                  "#prg{display:none;width:100%;background:#334155;border-radius:4px;overflow:hidden;margin-top:10px;height:18px;position:relative;}"
                  "#bar{width:0%;height:100%;background:#10b981;transition:width 0.2s;}"
                  "#txt{position:absolute;width:100%;text-align:center;font-size:11px;line-height:18px;color:#fff;font-weight:bold;top:0;left:0;}"
                  "</style></head><body><div class='box'>"
                  "<h2>🚜 EXCAVATOR EDGE</h2>"
                  "<p>Kutai Mining GPS Telemetry</p>"
                  "<div class='cur'>ID Saat Ini: ");
  html += String(EXCA_ID);
  html += F("</div>"
            "<div class='card'>"
            "<div class='card-title'>🏷️ Ganti ID Unit</div>"
            "<form method='POST' action='/save'>"
            "<input type='text' name='id' maxlength='7' placeholder='contoh: EXCA516' required>"
            "<button type='submit' class='btn-amber'>💾 SIMPAN & REBOOT</button>"
            "</form></div>"
            "<div class='card'>"
            "<div class='card-title'>⚡ Update Firmware (OTA)</div>"
            "<form id='otaForm' method='POST' action='/update' enctype='multipart/form-data'>"
            "<input type='file' name='update' accept='.bin' required id='firmwareFile'>"
            "<button type='submit' class='btn-green' id='btnUpload'>🚀 FLASH FIRMWARE (.BIN)</button>"
            "<div id='prg'><div id='bar'></div><div id='txt'>0%</div></div>"
            "</form><div id='otaStatus' role='status' style='font-size:12px;margin-top:10px;'></div></div>"
            "</div>"
            );
  String script = OTA_BROWSER_SCRIPT;
  script.replace("%OTA_AVAILABLE%", otaHttpServer ? "true" : "false");
  script.replace("%OTA_MAX%", String(otaPartitionLimit()));
  script.replace("%OTA_ROLE%", GPS_OTA_DEVICE_ROLE == 1 ? "EXCA" : "DT");
  html += script;
  html += "</body></html>";
  configServer.send(200, "text/html", html);
}

void handlePortalSave() {
  otaPortalTouch();
  if (configServer.hasArg("id")) {
    String newId = configServer.arg("id");
    newId.trim();
    newId.toUpperCase();
    if (newId.length() > 0 && newId.length() < sizeof(EXCA_ID)) {
      if (!otaReserveConfigSave()) {
        configServer.send(409, "text/plain", "Update sedang berlangsung atau perangkat menunggu restart.");
        return;
      }
      saveDeviceID(newId);
      String html = F("<!DOCTYPE html><html><head><meta charset='UTF-8'><meta name='viewport' content='width=device-width,initial-scale=1.0'>"
                      "<style>body{font-family:sans-serif;background:#0f172a;color:#fff;text-align:center;padding:40px;}"
                      ".box{background:#1e293b;padding:30px;border-radius:12px;max-width:360px;margin:auto;}"
                      "h2{color:#10b981;}</style></head><body><div class='box'>"
                      "<h2>✅ Berhasil Disimpan!</h2>"
                      "<p>ID Baru: <strong>");
      html += newId;
      html += F("</strong></p><p>ESP32 sedang reboot ke mode operasional normal...</p>"
                "</div></body></html>");
      configServer.send(200, "text/html", html);
      delay(1500);
      otaStopService();
      ESP.restart();
      return;
    }
  }
  configServer.send(400, "text/plain", "ID tidak valid");
}

void launchConfigPortal() {
  logMsg("==================================================");
  logMsg("⚙️ MEMASUKI MODE CONFIG PORTAL & OTA UPDATE");
  logMsg("==================================================");

  // Nyalakan semua LED sebagai indikasi visual masuk mode setting
  digitalWrite(LED_LOG, HIGH);
  digitalWrite(LED_TRANSFER, HIGH);
  digitalWrite(LED_REC, HIGH);

  WiFi.disconnect(true, true);
  delay(200);
  WiFi.mode(WIFI_AP);

  String apName = "SETTING_" + String(EXCA_ID);
  WiFi.softAP(apName.c_str());
  delay(300);

  IPAddress myIP = WiFi.softAPIP();
  logMsg("📡 Hotspot Aktif: " + apName);
  logMsg("🌐 Buka Browser di HP: http://" + myIP.toString());

  // Setup DNS Server untuk Captive Portal
  dnsServer.start(53, "*", myIP);

  configServer.on("/", HTTP_GET, handlePortalRoot);
  configServer.on("/save", HTTP_POST, handlePortalSave);

  // The page sends a raw image to the bounded streaming service on port 81.
  // Reject the old multipart endpoint rather than accept an unvalidated image.
  configServer.on("/update", HTTP_POST, []() {
    otaPortalTouch();
    configServer.send(405, "application/json", "{\"ok\":false,\"message\":\"Gunakan form update pada portal yang baru.\"}");
  });
  bool otaReady = otaStartService();
  if (!otaReady) logMsg("❌ Layanan OTA gagal dimulai; pengaturan ID tetap tersedia");

  // Tangani Captive Portal redirects (Android, iOS/Apple, Windows)
  configServer.onNotFound([]() {
    otaPortalTouch();
    configServer.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
    configServer.send(302, "text/plain", "");
  });

  configServer.begin();

  while (!otaPortalShouldExit()) {
    otaResetWatchdogIfRegistered();
    dnsServer.processNextRequest();
    configServer.handleClient();

    // Efek LED berkedip menunjukkan status portal aktif
    bool blinkOn = ((millis() / 300) % 2) == 0;
#if LED_LOG == LED_TRANSFER
    digitalWrite(LED_LOG, blinkOn ? HIGH : LOW);
#else
    digitalWrite(LED_LOG, blinkOn ? HIGH : LOW);
    digitalWrite(LED_TRANSFER, blinkOn ? LOW : HIGH);
#endif
    delay(2);
  }

  bool updated = otaPhase.load() == OTA_REBOOT;
  otaStopService();
  configServer.stop();
  dnsServer.stop();
  logMsg(updated ? "✅ Firmware tervalidasi; restart ke image baru" :
                   "⏳ Portal tidak aktif 3 menit; restart normal");
  delay(100);
  ESP.restart();
}

void checkBootButtonTrigger() {
  pinMode(PIN_BOOT_BTN, INPUT_PULLUP);
  if (digitalRead(PIN_BOOT_BTN) == LOW) {
    unsigned long pressStart = millis();
    logMsg("🔘 Tombol BOOT tertekan, tahan 3 detik untuk masuk Setting Mode...");
    while (digitalRead(PIN_BOOT_BTN) == LOW) {
      otaResetWatchdogIfRegistered();
      if (millis() - pressStart >= 3000) {
        logMsg("🎯 Trigger Config Portal AKTIF!");
        launchConfigPortal();
        return;
      }
      delay(50);
    }
    logMsg("ℹ️ Tombol BOOT dilepas sebelum 3 detik, boot normal dilanjutkan.");
  }
}

// ================= NVS WIFI CACHE =================
bool loadWifiCache(WifiCache &cache) {
  Preferences p;
  if (!p.begin("wificache", true)) {
    cache.valid = false;
    return false;
  }
  cache.valid = p.getBool("valid", false);
  cache.index = p.getInt("idx", -1);
  cache.channel = (uint8_t)p.getUChar("ch", 0);
  size_t len = p.getBytes("bssid", cache.bssid, 6);
  p.end();

  if (!cache.valid || cache.index < 0 || cache.index >= wifiCount ||
      cache.channel < 1 || cache.channel > 14 || len != 6) {
    cache.valid = false;
    return false;
  }
  return true;
}

void saveWifiCache(int index, uint8_t channel, const uint8_t *bssid) {
  if (index < 0 || index >= wifiCount || channel < 1 || channel > 14 || !bssid)
    return;

  WifiCache current;
  if (loadWifiCache(current)) {
    if (current.valid && current.index == index && current.channel == channel &&
        memcmp(current.bssid, bssid, 6) == 0) {
      return;
    }
  }

  Preferences p;
  if (p.begin("wificache", false)) {
    p.putBool("valid", true);
    p.putInt("idx", index);
    p.putUChar("ch", channel);
    p.putBytes("bssid", bssid, 6);
    p.end();
    logMsg("💾 WiFi cache saved to NVS: " + String(wifiList[index].ssid) +
           " CH=" + String(channel));
  }
}

// ================= IGNITION FILTER =================
bool shouldRecord(JsonDocument &doc) {
  int eventCode = doc["event_code"] | 0;
  int ignition = doc["ignition"] | -1;
  int inputStatus = doc["input_status"] | doc["din"] | -1;

  if (ignition == -1 && inputStatus != -1) {
    ignition = (inputStatus & 0x01) ? 1 : 0;
  }

  if (eventCode == 2 || eventCode == 3) {
    if (eventCode == 2) {
      recordState = REC_ACTIVE;
      logMsg("🔑 IGN ON -> ACTIVE");
    } else {
      if (recordState == REC_ACTIVE) {
        recordState = REC_COOLDOWN;
        ignOffTime = millis();
        logMsg("🔑 IGN OFF -> COOLDOWN (" + String(IGN_COOLDOWN_MS / 1000) +
               "s)");
      }
    }
    return true;
  }

  switch (recordState) {
  case REC_IDLE:
    if (ignition == 1 || ignition == -1) {
      recordState = REC_ACTIVE;
      WiFi.setSleep(false); // Pastikan modem langsung bangun
      logMsg("⏺️ -> ACTIVE (GPS stream detected)");
      return true;
    }
    return false;

  case REC_ACTIVE:
    if (ignition == 0) {
      recordState = REC_COOLDOWN;
      ignOffTime = millis();
      logMsg("⏸️ -> COOLDOWN (30s)");
    }
    return true;

  case REC_COOLDOWN:
    if (ignition == 1) {
      recordState = REC_ACTIVE;
      logMsg("⏺️ -> ACTIVE (kembali ON)");
      return true;
    }
    if (millis() - ignOffTime >= IGN_COOLDOWN_MS) {
      recordState = REC_IDLE;
      logMsg("⏹️ -> IDLE (cooldown 30s selesai)");
      return false;
    }
    return true;

  default:
    return false;
  }
}

// ================= PARSE JSON TO BINARY STRUCT =================
bool parseGpsToBinary(const char *json, TelemetryPacketBinary &pkt) {
  if (!sdReady) return false;
  StaticJsonDocument<1536> doc;
  static StaticJsonDocument<512> filter;
  static bool filterInitialized = false;
  if (!filterInitialized) {
    filter["imei"] = true;
    filter["event_code"] = true;
    filter["timestamp"] = true;
    filter["latitude"] = true;
    filter["lat"] = true;
    filter["longitude"] = true;
    filter["lon"] = true;
    filter["speed"] = true;
    filter["spd"] = true;
    filter["heading"] = true;
    filter["hdg"] = true;
    filter["course"] = true;
    filter["bearing"] = true;
    filter["angle"] = true;
    filter["odometer"] = true;
    filter["odo"] = true;
    filter["altitude"] = true;
    filter["alt"] = true;
    filter["ignition"] = true;
    filter["ign"] = true;
    filter["input_status"] = true;
    filter["in"] = true;
    filter["output_status"] = true;
    filter["out"] = true;
    filter["hdop"] = true;
    filter["hd"] = true;
    filter["mcu_temp"] = true;
    filter["temp"] = true;
    filter["external"] = true;
    filter["ext"] = true;
    filter["battery"] = true;
    filter["bat"] = true;
    filter["volt"] = true;
    filter["ibeacon"][0]["mac"] = true;
    filter["ibeacon"][0]["rssi"] = true;
    filter["ibutton"]["id"] = true;
    filter["ibutton"]["status"] = true;
    filter["ibutton"]["auth"] = true;
    filter["ib"]["id"] = true;
    filter["ib"]["st"] = true;
    filter["ib"]["au"] = true;
    filter["gsensor"]["x"] = true;
    filter["gsensor"]["y"] = true;
    filter["gsensor"]["z"] = true;
    filter["gs"]["x"] = true;
    filter["gs"]["y"] = true;
    filter["gs"]["z"] = true;
    filterInitialized = true;
  }

  DeserializationError err =
      deserializeJson(doc, json, DeserializationOption::Filter(filter));
  if (err) {
    logMsg("❌ JSON parse err: " + String(err.c_str()));
    return false;
  }

  if (!shouldRecord(doc))
    return false;

  // 1. Validasi IMEI (Wajib ada minimal 10 digit)
  const char *imeiStr = doc["imei"] | "";
  if (strlen(imeiStr) < 10) {
    logMsg("⚠️ GPS data skipped: IMEI missing/invalid (" + String(imeiStr) +
           ")");
    return false;
  }
  uint64_t parsedImei = strtoull(imeiStr, NULL, 10);
  if (parsedImei == 0) {
    logMsg("⚠️ GPS data skipped: IMEI is 0");
    return false;
  }

  // 2. Validasi Timestamp (Wajib ada & valid setelah tahun 2020)
  const char *ts = doc["timestamp"] | (doc["ts"] | "");
  uint32_t parsedTs = parseISO8601ToEpoch(ts);
  if (parsedTs < 1577836800UL) { // 2020-01-01 00:00:00 UTC
    logMsg("⚠️ GPS data skipped: Invalid timestamp (" + String(ts) + ")");
    return false;
  }

  // 3. Validasi Koordinat GPS (Wajib 3D Fix, bukan 0.0, 0.0)
  double lat = doc["latitude"] | (doc["lat"] | 0.0);
  double lon = doc["longitude"] | (doc["lon"] | 0.0);
  int32_t lat_x1e7 = (int32_t)(lat * 10000000.0);
  int32_t lon_x1e7 = (int32_t)(lon * 10000000.0);
  if (lat_x1e7 == 0 && lon_x1e7 == 0) {
    logMsg("⚠️ GPS data skipped: No GPS Fix (lat=0, lon=0)");
    return false;
  }

  // Lolos semua validasi -> Alokasikan sequence (lease block agar hemat SD write namun tetap crash-safe)
  if (seq == UINT32_MAX) return false;
  uint32_t nextSeq = seq + 1;
  if (nextSeq > seqPersisted) {
    uint32_t leaseTarget = (UINT32_MAX - seq < SEQ_PERSIST_LEASE)
                               ? UINT32_MAX
                               : seq + SEQ_PERSIST_LEASE;
    if (!writeUint(SEQ_FILE, leaseTarget)) return false;
    seqPersisted = leaseTarget;
  }
  seq = nextSeq;

  initBinaryPacket(pkt, EXCA_ID, seq);
  pkt.imei = parsedImei;
  pkt.timestamp = parsedTs;
  pkt.lat_x1e7 = lat_x1e7;
  pkt.lon_x1e7 = lon_x1e7;

  double spd = doc["speed"] | (doc["spd"] | 0.0);
  pkt.speed_x10 = (uint16_t)(spd * 10.0);
  pkt.heading =
      (uint16_t)(doc["heading"] |
                 (doc["hdg"] |
                  (doc["course"] | (doc["bearing"] | (doc["angle"] | 0)))));
  pkt.altitude = doc["altitude"] | (doc["alt"] | 0);

  double ext = doc["external"] | (doc["volt"] | (doc["battery"] | 0.0));
  if (ext > 100.0) {
    pkt.bat_mv = (uint16_t)ext;
  } else {
    pkt.bat_mv = (uint16_t)(ext * 1000.0);
  }

  if (doc["input_status"].is<const char *>()) {
    const char *inp = doc["input_status"].as<const char *>();
    uint8_t mask = 0;
    for (int i = 0; inp[i] && i < 8; i++) {
      if (inp[i] == '1')
        mask |= (1 << i);
    }
    pkt.input_status = mask;
  } else {
    pkt.input_status = (uint8_t)(doc["input_status"] | 0);
  }

  // Parse Ignition
  int ignVal = doc["ignition"] | (doc["ign"] | -1);
  if (ignVal != -1) {
    pkt.ignition = (ignVal > 0) ? 1 : 0;
  } else {
    pkt.ignition = (pkt.input_status & 0x02) ? 1 : 0;
  }

  if (doc.containsKey("ibeacon") && doc["ibeacon"].size() > 0) {
    const char *macStr = doc["ibeacon"][0]["mac"] | "";
    int rssi = doc["ibeacon"][0]["rssi"] | 0;
    if (strlen(macStr) >= 12) {
      unsigned int m[6] = {0};
      sscanf(macStr, "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4],
             &m[5]);
      for (int i = 0; i < 6; i++)
        pkt.beacon_mac[i] = (uint8_t)m[i];
      pkt.beacon_rssi = (int8_t)rssi;
    }
  }

  // Parse iButton (Driver ID)
  if (doc.containsKey("ibutton") && !doc["ibutton"].isNull()) {
    const char *ibHex = doc["ibutton"]["id"] | "";
    if (strlen(ibHex) > 0) {
      pkt.ibutton_id = (uint32_t)strtoul(ibHex, NULL, 16);
    } else {
      pkt.ibutton_id = 0;
    }
    const char *ibStatus = doc["ibutton"]["status"] | "";
    bool ibAuth = doc["ibutton"]["auth"] | false;
    uint8_t ibFlags = 0;
    if (strcmp(ibStatus, "login") == 0)
      ibFlags |= 0x01;
    if (ibAuth)
      ibFlags |= 0x02;
    pkt.ibutton_flags = ibFlags;
  } else if (doc.containsKey("ib") && !doc["ib"].isNull()) {
    const char *ibHex = doc["ib"]["id"] | "";
    if (strlen(ibHex) > 0) {
      pkt.ibutton_id = (uint32_t)strtoul(ibHex, NULL, 16);
    } else {
      pkt.ibutton_id = 0;
    }
    const char *ibStatus = doc["ib"]["st"] | (doc["ib"]["status"] | "");
    bool ibAuth = doc["ib"]["au"] | (doc["ib"]["auth"] | false);
    uint8_t ibFlags = 0;
    if (strcmp(ibStatus, "login") == 0)
      ibFlags |= 0x01;
    if (ibAuth)
      ibFlags |= 0x02;
    pkt.ibutton_flags = ibFlags;
  } else {
    pkt.ibutton_id = 0;
    pkt.ibutton_flags = 0;
  }

  // Parse G-Sensor (x, y, z)
  if (doc.containsKey("gsensor") && !doc["gsensor"].isNull()) {
    pkt.gs_x = (int16_t)(doc["gsensor"]["x"] | 0);
    pkt.gs_y = (int16_t)(doc["gsensor"]["y"] | 0);
    pkt.gs_z = (int16_t)(doc["gsensor"]["z"] | 0);
  } else if (doc.containsKey("gs") && !doc["gs"].isNull()) {
    pkt.gs_x = (int16_t)(doc["gs"]["x"] | 0);
    pkt.gs_y = (int16_t)(doc["gs"]["y"] | 0);
    pkt.gs_z = (int16_t)(doc["gs"]["z"] | 0);
  } else {
    pkt.gs_x = 0;
    pkt.gs_y = 0;
    pkt.gs_z = 0;
  }

  pkt.flags = 0x01; // Bit0 = GPS 3D Fix Valid

  finalizeBinaryPacket(pkt);
  return true;
}

// ================= GPS UART HANDLER =================
static unsigned long lastValidPktTime = 0;
static unsigned long lastGpsByteTime = 0;
static uint32_t gpsByteCount = 0;
static unsigned long lastDiagLogTime = 0;
static unsigned long lastUartRecoveryTime = 0;
static bool firstByteLogged = false;
static bool firstValidPktLogged = false;

void resetParser() {
  bufLen = 0;
  brace = 0;
  collecting = false;
}

void initSerial2() {
  Serial2.setRxBufferSize(2048);
  Serial2.begin(GPS_BAUD);
  Serial2.setPins(RXD2, TXD2);
  delay(1500);
  unsigned long tFlush = millis();
  while (Serial2.available() && millis() - tFlush < 500) {
    Serial2.read();
  }
  logMsg("🔌 [UART] Serial2 initialized RX=" + String(RXD2) + " TX=" + String(TXD2) + " @" + String(GPS_BAUD) + " (buffer flushed)");
}

void handleGPS() {
  while (Serial2.available()) {
    char c = Serial2.read();
    lastGpsByteTime = millis();
    gpsByteCount++;

    if (!firstByteLogged) {
      firstByteLogged = true;
      logMsg("📡 [UART] First RX byte received from GPS!");
    }

    if (!collecting) {
      if (c == '{') {
        collecting = true;
        brace = 1;
        bufLen = 0;
        buf[bufLen++] = c;
        startJson = millis();
      }
      continue;
    }

    if (bufLen < BUF_SIZE - 1) {
      buf[bufLen++] = c;
    } else {
      logMsg("⚠️ GPS overflow");
      resetParser();
      continue;
    }

    if (c == '{')
      brace++;
    if (c == '}')
      brace--;

    if (brace == 0) {
      buf[bufLen] = '\0';

      TelemetryPacketBinary pkt;
      bool parsed = parseGpsToBinary(buf, pkt);
      // Release this completed frame before ACK waits service more GPS bytes.
      resetParser();
      if (parsed) {
        lastValidPktTime = millis();
        if (!firstValidPktLogged) {
          firstValidPktLogged = true;
          logMsg("✨ [UART] First valid telemetry packet received!");
        }
        uint32_t offMqtt = readUint(MQTT_OFFSET_FILE, 0);
        uint32_t sizeBefore = 0;
        File fCheck = SD.open(LOG_FILE_BIN, FILE_READ);
        if (fCheck) {
          sizeBefore = fCheck.size();
          fCheck.close();
        }
        bool backlogClean = (offMqtt == sizeBefore) &&
                            (sizeBefore % sizeof(TelemetryPacketBinary) == 0);
        // ACK may only advance past this record, even if more are appended.
        const uint32_t recordEnd = sizeBefore + sizeof(TelemetryPacketBinary);
        bool recordStored = false;

        // 1. Simpan 64-byte raw struct ke SD Card
        if (appendBinaryRecord(pkt)) {
          recordStored = true;
          statLogged++;
          digitalWrite(LED_LOG, HIGH);
          ledLogTimer = millis();

          uint32_t curSize = 0;
          File fc = SD.open(LOG_FILE_BIN, FILE_READ);
          if (fc) {
            curSize = fc.size();
            fc.close();
          }
          uint32_t pendingBytes = (curSize > offMqtt) ? (curSize - offMqtt) : 0;
          float pendingMB = pendingBytes / (1024.0 * 1024.0);
          uint32_t pendingRecords =
              pendingBytes / sizeof(TelemetryPacketBinary);
          bool isPto = (pkt.input_status & 0x01);
          bool isIgn = (pkt.ignition == 1);
          logMsg("📍 [BIN] LOGGED #" + String(statLogged) + " | IGN:" +
                 (isIgn ? "ON" : "OFF") + " | PTO:" + (isPto ? "ON" : "OFF") +
                 " (IN:0x" + String(pkt.input_status, HEX) +
                 ") | Backlog: " + String(pendingMB, 3) + " MB (" +
                 String(pendingRecords) + " records)");
        }

        // 2. ⚡ REAL-TIME DIRECT BINARY MQTT: Jika online & backlog bersih
        if (!busy && recordStored && backlogClean &&
            !networkSwitching && isInternetWifi() && mqtt.connected()) {
          busy = true;
          if (publishBinaryWithAck(pkt, 2) && sdReady) {
            bool checkpointed = writeUint(MQTT_OFFSET_FILE, recordEnd) &&
                                writeUint(DT_OFFSET_FILE, recordEnd);
            logMsg(checkpointed ? "⚡ MQTT ACK and SD checkpoint confirmed" :
                                 "⚠️ MQTT ACK received; SD checkpoint needs recovery");
          }
          busy = false;
        }
      }

      // Preserve any partial next frame collected while waiting for ACK.
      continue;
    }
  }

  // 1. Reset parser bila transmisi JSON terhenti di tengah jalan
  if (collecting && (millis() - startJson > 2000)) {
    logMsg("⚠️ GPS parse timeout (>2s), resyncing parser...");
    resetParser();
  }

  // 2. Periodic UART Health Monitoring & Diagnostic Logger (tiap 30 detik)
  unsigned long now = millis();
  if (now - lastDiagLogTime >= 30000) {
    lastDiagLogTime = now;
    if (gpsByteCount > 0) {
      logMsg("📊 [UART Health] Total RX bytes=" + String(gpsByteCount) + 
             ", last RX " + String((now - lastGpsByteTime) / 1000) + "s ago, last valid pkt " +
             (lastValidPktTime > 0 ? String((now - lastValidPktTime) / 1000) + "s ago" : "never"));
    } else {
      logMsg("⚠️ [UART Health] No serial bytes received yet after " + String(now / 1000) + "s of boot");
    }
  }

  // 3. Low-Level UART Hardware Recovery jika TIDAK ADA RX BYTES sama sekali
  // Grace period 10 detik pertama boot; recovery interval tiap 15 detik jika mati
  if (gpsByteCount == 0 || (now - lastGpsByteTime > 15000)) {
    if (now >= 10000 && (now - lastUartRecoveryTime >= 15000)) {
      lastUartRecoveryTime = now;
      logMsg("🔄 [UART Recovery] No RX bytes detected (silence >15s). Restarting Serial2...");
      Serial2.end();
      delay(50);
      resetParser();
      initSerial2();
      logMsg("✅ [UART Recovery] Serial2 recovery complete");
    }
  }
}

// ================= PERSISTENT FAST WIFI CONNECT =================
// Keepalive/disconnect can write while idle. Prevent nested GPS publishing.
void serviceMqttIo() {
  bool wasBusy = busy;
  busy = true;
  handleGPS();
  busy = wasBusy;
}

void serviceNetworkWait() {
  handleGPS();
  if (isInternetWifi() && mqtt.connected()) mqtt.loop();
  if (busy) {
    WiFiClient pending = server.available();
    if (pending) { pending.println("BUSY"); pending.stop(); }
  }
}

#include "network_wifi.h"

bool queueHasPending(const char *logPath, const char *offsetPath) {
  if (!sdReady || !SD.exists(logPath)) return false;
  uint32_t offset = readUint(offsetPath, 0);
  if (!sdReady) return false;
  File f = SD.open(logPath, FILE_READ);
  if (!f) { storageFault("queue status read"); return false; }
  uint32_t size = f.size(); f.close();
  if (size % sizeof(TelemetryPacketBinary) || offset % sizeof(TelemetryPacketBinary) || offset > size) {
    storageFault("queue status boundary"); return false;
  }
  return offset < size;
}

// ================= MQTT CLIENT & ACK =================
bool connectMQTT() {
  if (networkSwitching || !isInternetWifi()) return false;
  if (mqtt.connected())
    return true;

  String clientId = String(EXCA_ID);
  mqtt.setServer(MQTT_SERVER, MQTT_PORT);
  mqtt.setCallback([](char *topic, byte *payload, unsigned int length) {
    String msg;
    for (int i = 0; i < length; i++)
      msg += (char)payload[i];
    msg.trim();

    StaticJsonDocument<256> doc;
    DeserializationError err = deserializeJson(doc, msg);
    if (!err) {
      const char *id = doc["id"] | "";
      const char *st = doc["status"] | "";
      if (String(st) == "ok" && String(id).length() > 0) {
        lastAckMsgId = String(id);
        ackReceived = true;
      }
    }
  });

  if (mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASS)) {
    ackTopic = "kutai/fleet/ack_binary/" + String(EXCA_ID);
    if (!mqtt.subscribe(ackTopic.c_str())) {
      clearMqttTransport();
      logMsg("❌ MQTT ACK subscription write failed");
      return false;
    }
    logMsg("✅ MQTT connected (Binary Ingest), sub: " + ackTopic);
    return true;
  }

  return false;
}

bool publishBinaryWithAck(const TelemetryPacketBinary &pkt, int maxRetry) {
  String msgId = getPacketUID(pkt);

  for (int attempt = 1; attempt <= maxRetry; attempt++) {
    esp_task_wdt_reset();
    if (!mqtt.connected()) {
      if (!connectMQTT())
        return false;
    }

    ackReceived = false;
    lastAckMsgId = "";

    // Direct publish 64 raw bytes
    if (!mqtt.publish(MQTT_BINARY_TOPIC, (const uint8_t *)&pkt, sizeof(pkt))) {
      logMsg("❌ Binary Publish error");
      return false;
    }

    // Blink LED on publish
    digitalWrite(LED_LOG, HIGH);
    ledLogTimer = millis();

    statMqttSent++;
    unsigned long t0 = millis();
    while (millis() - t0 < 2000) {
      esp_task_wdt_reset();
      handleGPS();
      mqtt.loop();
      if (!isInternetWifi() || !mqtt.connected()) return false;
      if (ackReceived && lastAckMsgId == msgId) {
        return true;
      }
      delay(5);
    }
    logMsg("🔁 ACK timeout #" + String(attempt));
  }
  return false;
}

#define BULK_PUBLISH_RECORDS 16

bool publishBinaryBulkWithAck(const uint8_t *bulkBuffer, size_t totalBytes,
                              const String &lastMsgId, int maxRetries = 2) {
  for (int attempt = 1; attempt <= maxRetries; attempt++) {
    esp_task_wdt_reset();
    handleGPS();
    if (!mqtt.connected()) {
      if (!connectMQTT())
        return false;
    }

    ackReceived = false;
    lastAckMsgId = "";

    int count = totalBytes / sizeof(TelemetryPacketBinary);

    if (!mqtt.publish(MQTT_BINARY_TOPIC, bulkBuffer, totalBytes)) {
      logMsg("❌ Binary Bulk Publish error");
      return false;
    }

    // Blink LED on publish
    digitalWrite(LED_LOG, HIGH);
    ledLogTimer = millis();

    statMqttSent += count;
    unsigned long t0 = millis();
    while (millis() - t0 < 3000) {
      esp_task_wdt_reset();
      handleGPS();
      mqtt.loop();
      if (!isInternetWifi() || !mqtt.connected()) return false;
      if (ackReceived && lastAckMsgId == lastMsgId) {
        return true;
      }
      delay(5);
    }
    logMsg("🔁 Bulk ACK timeout #" + String(attempt));
  }
  return false;
}

// ================= BACKLOG BINARY UPLOADER (BULK BATCH) =================
bool publishBinaryQueueChunk(const char *logPath, const char *offsetPath,
                             int maxRecords) {
  if (!sdReady) return false;
  uint32_t offset = readUint(offsetPath, 0);
  if (!sdReady) return false;

  File f = SD.open(logPath, FILE_READ);
  if (!f)
    return false;

  if (offset > f.size() || offset % sizeof(TelemetryPacketBinary) ||
      f.size() % sizeof(TelemetryPacketBinary)) {
    f.close(); storageFault("invalid queue size/offset"); return false;
  }
  if (offset == f.size()) {
    f.close();
    return true;
  }

  // Offset has already been checked against the 66-byte record boundary
  offset =
      (offset / sizeof(TelemetryPacketBinary)) * sizeof(TelemetryPacketBinary);
  if (!f.seek(offset)) {
    f.close();
    return false;
  }

  int sentCount = 0;
  TelemetryPacketBinary batchBuf[BULK_PUBLISH_RECORDS];

  while (f.available() >= sizeof(TelemetryPacketBinary) &&
         sentCount < maxRecords) {
    esp_task_wdt_reset();
    handleGPS();
    if (!sdReady) { f.close(); return false; }

    if (!mqtt.connected()) {
      if (!connectMQTT()) {
        f.close();
        return false;
      }
    }

    int toRead = min((int)BULK_PUBLISH_RECORDS, maxRecords - sentCount);
    int validInBatch = 0;
    uint32_t batchStartPos = f.position();

    for (int i = 0;
         i < toRead && f.available() >= sizeof(TelemetryPacketBinary); i++) {
      TelemetryPacketBinary pkt;
      size_t rb = f.read((uint8_t *)&pkt, sizeof(pkt));
      if (rb != sizeof(pkt)) {
        f.close(); storageFault("short queue read"); return false;
      }

      if (validateBinaryPacket(pkt)) {
        batchBuf[validInBatch++] = pkt;
      } else {
        f.close(); storageFault("corrupt queue record; preserved"); return false;
      }
    }

    if (validInBatch == 0) {
      f.close(); return false;
    }

    String lastId = getPacketUID(batchBuf[validInBatch - 1]);
    size_t sendBytes = validInBatch * sizeof(TelemetryPacketBinary);

    if (!publishBinaryBulkWithAck((const uint8_t *)batchBuf, sendBytes, lastId,
                                  2)) {
      logMsg("⚠️ Bulk publish fail at offset " + String(batchStartPos));
      f.close();
      return false;
    }

    if (!sdReady || !writeUint(offsetPath, f.position())) { f.close(); return false; }
    // Sinkronkan dt_offset agar DT tidak menduplikasi relay backlog yang sudah diupload langsung oleh EXCA
    uint32_t curDtOff = readUint(DT_OFFSET_FILE, 0);
    if (!sdReady) { f.close(); return false; }
    if (f.position() > curDtOff) {
      if (!writeUint(DT_OFFSET_FILE, f.position())) { f.close(); return false; }
    }
    sentCount += validInBatch;
  }

  f.close();
  statChunksUploaded++;
  logMsg("✅ Binary Chunk published: " + String(sentCount) + " records");
  return true;
}

bool hasUploadBacklog() {
  return queueHasPending(LOG_FILE_BIN, MQTT_OFFSET_FILE);
}

bool tryInternetAndPublishChunk() {
  if (!sdReady || !connectKnownInternet() || !connectMQTT()) return false;
  if (!hasUploadBacklog()) return sdReady;
  return publishBinaryQueueChunk(LOG_FILE_BIN, MQTT_OFFSET_FILE, NETWORK_UPLOAD_RECORDS);
}

// ================= COMPACTION =================
bool compactBinaryFile(const char *logPath, const char *mqttOffsetPath,
                       const char *dtOffsetPath, const char *tempPath) {
  if (!sdReady) return false;
  uint32_t offMqtt = readUint(mqttOffsetPath, 0);
  uint32_t offDt = readUint(dtOffsetPath, 0);
  if (!sdReady) return false;
  uint32_t offset = (offMqtt > 0 && offDt > 0) ? min(offMqtt, offDt) : max(offMqtt, offDt);
  if (offset % sizeof(TelemetryPacketBinary)) { storageFault("unaligned compaction offset"); return false; }
  if (offset < 4096) return true;
  uint32_t targets[2] = {offMqtt >= offset ? offMqtt - offset : 0,
                         offDt >= offset ? offDt - offset : 0};
  bool wasBusy = busy;
  busy = true;  // GPS keeps recording, but cannot change upload offsets mid-copy.
  bool ok = storageCompactQueue(logPath, tempPath, mqttOffsetPath, dtOffsetPath,
                                 offset, targets, handleGPS, sdReady);
  busy = wasBusy;
  if (!ok) storageFault("compaction requires recovery");
  else logMsg("✅ SD compaction committed with both offsets");
  return ok;
}

// ================= CLIENT LOCAL TCP (DT RELAY) =================
bool waitTcpMsg(WiFiClient &c, String expect, unsigned long timeoutMs = 3000) {
  String line;
  return readNetworkLine(c, line, timeoutMs, handleGPS) && sdReady && line == expect;
}

// Keep each batch within one source/IMEI even after a unit ID or tracker change.
bool findRelayBatchEnd(File &file, uint32_t start, uint32_t total,
                       uint32_t &end) {
  const uint32_t limit = start + min((uint32_t)RELAY_BATCH_BYTES, total - start);
  if (!file.seek(start)) return false;
  TelemetryPacketBinary first{}, pkt;
  end = start;
  while (end < limit) {
    esp_task_wdt_reset();
    handleGPS();
    if (!sdReady) return false;
    if (file.read((uint8_t *)&pkt, sizeof(pkt)) != sizeof(pkt) ||
        !validateBinaryPacket(pkt)) return false;
    if (end == start) first = pkt;
    if (memcmp(first.src, pkt.src, sizeof(pkt.src)) || first.imei != pkt.imei) break;
    end += sizeof(pkt);
  }
  return end > start;
}

void handleClient(WiFiClient client) {
  if (!sdReady) { client.println("STORAGE_ERROR"); client.stop(); return; }
  if (busy) {
    client.println("BUSY");
    client.flush();
    client.stop();
    return;
  }

  // 🛡️ Jika EXCA sedang online (terkoneksi WiFi & MQTT ke VPS), EXCA upload mandiri.
  // Relay via DT di-bypass karena data sudah / sedang dikirim langsung ke server.
  if (!networkSwitching && isInternetWifi() && mqtt.connected()) {
    logMsg("ℹ️ EXCA online via WiFi/MQTT (direct upload). Relay ke DT di-bypass.");
    client.println("NO_DATA");
    client.flush();
    client.stop();
    return;
  }

  busy = true;
  digitalWrite(LED_TRANSFER, HIGH);
  logMsg("🔌 DT client connected [BINARY STREAM]");

  if (!waitTcpMsg(client, "HELLO_BATCH_V1", 3000)) {
    client.println("PROTOCOL_ERROR");
    client.stop();
    digitalWrite(LED_TRANSFER, LOW);
    busy = false;
    return;
  }

  client.println("READY_BATCH_V1");

  if (!waitTcpMsg(client, "GET_BIN", 3000)) {
    client.println("PROTOCOL_ERROR");
    client.stop();
    digitalWrite(LED_TRANSFER, LOW);
    busy = false;
    return;
  }

  File f = SD.open(LOG_FILE_BIN, FILE_READ);
  if (!f) {
    client.println(SD.exists(LOG_FILE_BIN) ? "STORAGE_ERROR" : "NO_DATA");
    client.stop();
    digitalWrite(LED_TRANSFER, LOW);
    busy = false;
    return;
  }

  uint32_t dtOffset = readUint(DT_OFFSET_FILE, 0);
  if (!sdReady) {
    client.println("STORAGE_ERROR"); f.close(); client.stop();
    digitalWrite(LED_TRANSFER, LOW); busy = false; return;
  }
  uint32_t totalSize = f.size();
  if (dtOffset % sizeof(TelemetryPacketBinary) || dtOffset > totalSize) {
    client.println("STORAGE_ERROR"); f.close(); client.stop();
    digitalWrite(LED_TRANSFER, LOW); busy = false; return;
  }
  if (totalSize % sizeof(TelemetryPacketBinary) != 0) {
    logMsg("❌ EXCA log has an incomplete record; refusing relay");
    client.println("STORAGE_ERROR");
    f.close();
    client.stop();
    digitalWrite(LED_TRANSFER, LOW);
    busy = false;
    return;
  }

  if (dtOffset >= totalSize) {
    client.println("NO_DATA");
    f.close();
    client.stop();
    digitalWrite(LED_TRANSFER, LOW);
    busy = false;
    return;
  }

  // One independently acknowledged batch per TCP connection.
  // A DT can fetch several batches on the same Wi-Fi association.
  uint32_t batchEnd;
  if (!findRelayBatchEnd(f, dtOffset, totalSize, batchEnd)) {
    client.println("STORAGE_ERROR");
    f.close();
    client.stop();
    digitalWrite(LED_TRANSFER, LOW);
    busy = false;
    return;
  }
  client.printf("START_BIN %u %u\n", dtOffset, batchEnd);

  if (!f.seek(dtOffset)) {
    f.close();
    client.stop();
    digitalWrite(LED_TRANSFER, LOW);
    busy = false;
    return;
  }

  uint8_t buffer[1024];
  uint32_t totalToSend = batchEnd - dtOffset;
  uint32_t bytesSent = 0;
  bool success = true;
  uint32_t sendStarted = millis();

  while (f.available() && bytesSent < totalToSend && client.connected()) {
    esp_task_wdt_reset();
    handleGPS();
    if (!sdReady || !networkRemaining(millis(), sendStarted, RELAY_SESSION_BUDGET_MS)) {
      success = false; break;
    }

    int toRead = min((uint32_t)sizeof(buffer), totalToSend - bytesSent);
    int bytesRead = f.read(buffer, toRead);
    if (bytesRead > 0) {
      uint32_t remaining = networkRemaining(millis(), sendStarted, RELAY_SESSION_BUDGET_MS);
      int written = writeNetworkBytes(client, buffer, bytesRead, remaining, handleGPS);
      if (written != bytesRead) {
        success = false;
        break;
      }
      bytesSent += bytesRead;
    } else {
      success = false;
      break;
    }
    delay(1);
  }

  f.close();

  // Wait for DT's ACK
  if (success && bytesSent == totalToSend) {
    String resp;
    bool dtAckOk = readNetworkLine(client, resp, 8000, handleGPS) &&
                   sdReady && isExactBinaryTransferAck(resp.c_str(), batchEnd);

    if (dtAckOk) {
      if (writeUint(DT_OFFSET_FILE, batchEnd) &&
          readUint(DT_OFFSET_FILE, UINT32_MAX) == batchEnd) {
        client.println("COMMITTED_BIN " + String(batchEnd));
      }
      logMsg("✅ DT Binary Transfer confirmed by ACK: " + String(totalToSend) +
             " bytes (" + String(totalToSend / sizeof(TelemetryPacketBinary)) +
             " records)");
    }
  }

  client.stop();
  digitalWrite(LED_TRANSFER, LOW);
  busy = false;
}

// ================= LED STATE =================
void updateLedRec() {
  // DINONAKTIFKAN agar tidak bentrok dengan kedipan data masuk/publish
  // Biarkan LED hanya berkedip saat ada data GPS masuk dan saat publish MQTT
}

// ================= SETUP =================
void setup() {
  Serial.begin(115200);
  delay(1000);

  logMsg("=== GPSTAMBANG EXCA V2 BATCH_V1 STARTING ===");

  // 1. Baca Device ID dari NVS
  loadDeviceID();
  logMsg("🏷️ Loaded Unit ID: " + String(EXCA_ID) + " (AP SSID: " + String(AP_SSID) + ")");

  // 2. Jika ID masih default (EXCACONFIG), langsung otomatis buka Hotspot Setting
  if (strcmp(EXCA_ID, DEFAULT_EXCA_ID) == 0) {
    logMsg("⚠️ Unit ID masih default (EXCACONFIG)! Otomatis membuka Config Portal...");
    launchConfigPortal();
  }

  // 3. Cek apakah tombol BOOT sedang ditekan untuk masuk Web Config Portal
  checkBootButtonTrigger();

  esp_task_wdt_config_t wdt_config = {.timeout_ms = WDT_TIMEOUT_SEC * 1000,
                                      .idle_core_mask = 0,
                                      .trigger_panic = true};
  esp_task_wdt_reconfigure(&wdt_config);
  logMsg("🐕 Watchdog configured: " + String(WDT_TIMEOUT_SEC) + "s");

  pinMode(LED_LOG, OUTPUT);
  pinMode(LED_TRANSFER, OUTPUT);
  pinMode(LED_REC, OUTPUT);

  // NYALAKAN LED DI AWAL BOOTING UNTUK INDIKASI
  digitalWrite(LED_LOG, HIGH);
  digitalWrite(LED_TRANSFER, HIGH);
  digitalWrite(LED_REC, HIGH);

  pinMode(RXD2, INPUT_PULLUP);
  initSerial2();

  mqtt.setBufferSize(4096);
  mqtt.setSocketTimeout(2);
  espClient.setService(serviceMqttIo);
  espClient.setConnectionTimeout(NETWORK_TCP_CONNECT_MS);

  initSD();

  WiFi.mode(WIFI_AP_STA);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  WiFi.setSleep(false); // Pastikan SoftAP P2P selalu responsif 24/7 saat DT mendekat
  WiFi.setAutoReconnect(false);
  WiFi.softAP(AP_SSID, AP_PASS, 1, 0, 4); // Channel 1, broadcast, max 4 klien
  server.begin();

  // MATIKAN LED KETIKA SETUP SELESAI
  digitalWrite(LED_REC, LOW);
  digitalWrite(LED_LOG, LOW);
  digitalWrite(LED_TRANSFER, LOW);

  // Watchdog task didaftarkan di paling akhir setup setelah semua inisialisasi selesai
  esp_task_wdt_add(NULL);

  logMsg("✅ " + String(EXCA_ID) + " V2 READY (66B Packet, Relay Batch V1)");
}

// ================= MAIN LOOP =================
void loop() {
  esp_task_wdt_reset();

  // Cek tombol BOOT kapan saja saat operasional (jika ditekan dan ditahan 3 detik)
  if (digitalRead(PIN_BOOT_BTN) == LOW) {
    checkBootButtonTrigger();
  }

  handleGPS();

  if (digitalRead(LED_LOG) == HIGH && millis() - ledLogTimer > 100) {
    digitalWrite(LED_LOG, LOW);
  }

  updateLedRec();

  if (recordState == REC_COOLDOWN && millis() - ignOffTime >= IGN_COOLDOWN_MS) {
    recordState = REC_IDLE;
    logMsg("⏹️ -> IDLE (cooldown 30s selesai)");
  }

  WiFiClient c = server.available();
  if (c) {
    handleClient(c);
  }

  if (!networkSwitching && isInternetWifi() && mqtt.connected()) {
    mqtt.loop();
  }

  static unsigned long lastSDCheck = 0;
  if (millis() - lastSDCheck > 5000) {
    lastSDCheck = millis();
    checkSDHealth();
  }

  unsigned long now = millis();
  if (!isInternetWifi() && mqtt.connected()) clearMqttTransport();
  if (!busy && sdReady && internetRetry.due(now)) {
    busy = true;
    bool ok = tryInternetAndPublishChunk();
    busy = false;
    now = millis();
    if (!sdReady) internetRetry.success(now, 1000);
    else if (ok) internetRetry.success(now, hasUploadBacklog() ? NETWORK_DRAIN_INTERVAL_MS : NETWORK_IDLE_INTERVAL_MS);
    else if (!isInternetWifi()) internetRetry.success(now, NETWORK_IDLE_INTERVAL_MS + random(0, 2001));
    else internetRetry.fail(now, random(0, 2001));
  }

  // SoftAP selalu aktif untuk P2P DT; jangan aktifkan modem-sleep agar beacon & TCP tetap responsif
  WiFi.setSleep(false);
  if (recordState == REC_IDLE && WiFi.status() != WL_CONNECTED) {
    delay(10);
  }

  now = millis();
  if (now - lastCompact >= COMPACT_INTERVAL) {
    lastCompact = now;
    compactBinaryFile(LOG_FILE_BIN, MQTT_OFFSET_FILE, DT_OFFSET_FILE,
                      COMPACT_TEMP_FILE);
  }

  if (ESP.getFreeHeap() < HEAP_MIN_BYTES) {
    logMsg("❌ Heap kritis: " + String(ESP.getFreeHeap()) +
           " bytes, RESTARTING...");
    delay(1000);
    ESP.restart();
  }

  delay(2);
}
