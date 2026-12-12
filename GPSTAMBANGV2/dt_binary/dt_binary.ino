/**
 * DUMP TRUCK BINARY EDITION - 64-Byte Ultra High-Performance Firmware
 *
 * Features:
 * 1. 64-Byte Fixed-Size Raw Binary Telemetry Storage (85% storage & bandwidth
 * saving)
 * 2. Persistent Fast WiFi Connect via NVS Preferences (<500ms) with Smart Scan
 * Fallback
 * 3. High-Speed P2P TCP Binary Harvester from EXCA AP (<1s per 10k data)
 * 4. Dual Backlog Clearance (DT Own Binary Log + Relayed EXCA Binary Log)
 * 5. Direct 64-Byte Binary MQTT Ingestion
 * 6. SD Card Self-Healing & Hot-Plug Auto Re-mount
 * 7. Modem-Sleep Power Saving during 30s Cooldown / IDLE
 *
 * Last Edited: 2026-12-08
 * Changelog (2026-12-07 / 2026-12-08):
 * - Filter MQTT ACK wildcard dengan expectedAckMsgId agar ACK antar DT tidak bertabrakan.
 * - Optimasi roaming 3x NanoStation M2: fast-connect 1200ms, min RSSI -86 dBm,
 *   anti sticky-client (disconnect cepat + skipWifiCacheOnce agar langsung scan AP terkuat
 *   dan tidak balik ke BSSID lama), serta fallback scan jika fast-connect mendarat di RSSI < -85 dBm.
 * - Tunda scan EXCA saat sedang menguras backlog MQTT di zona gateway.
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
#define GPS_OTA_DEVICE_ROLE 2
#include "ota_portal.h"
#include "ota_browser_script.h"


// ================= PIN CONFIGURATION =================
#define PIN_BOOT_BTN 0 // Tombol BOOT pada ESP32 (Active LOW)
#define GPS_RX 16
#define GPS_TX 17
#define SD_CS 5

#define LED_REC 13
#define LED_GPS 13
#define LED_EXCA 13
#define LED_MQTT 13

// ================= WATCHDOG & MEMORY =================
#define WDT_TIMEOUT_SEC 30
#define HEAP_MIN_BYTES 20000

// ================= ID DEVICE (NVS Dynamic) =================
#define DEFAULT_DT_ID "DTCONFIG"
char DT_ID[16] = DEFAULT_DT_ID;



// ================= UART GPS =================
#define GPS_BAUD 115200

// ================= EXCA P2P HARVESTING =================
const char *EXCA_PASS = "12345678";
const uint16_t EXCA_PORT = 5000;
IPAddress excaIP(192, 168, 4, 1);

// ================= MQTT BROKER =================
const char *MQTT_SERVER = "34.101.180.48";
const uint16_t MQTT_PORT = 1883;
const char *MQTT_USER = "kutai";
const char *MQTT_PASS = "79750d76450466d56b9f44926f38614a3846bdbf";
const char *MQTT_BINARY_TOPIC = "kutai/fleet/binary";

#include "cooperative_mqtt_client.h"
CooperativeMqttClient espClient;
PubSubClient mqtt(espClient);

// ================= INTERNET WIFI GATEWAYS =================
struct WifiCredential {
  const char *ssid;
  const char *pass;
};

WifiCredential wifiList[] = {{"WIFI_GATEWAY_MINING_11", "46448951"},
                             {"HOTSPOT_DT_KEAMANAN", "46448951"}};
const int wifiCount = sizeof(wifiList) / sizeof(wifiList[0]);

// ================= PERSISTENT FAST WIFI (NVS) =================
struct WifiCache {
  bool valid;
  int index;
  uint8_t channel;
  uint8_t bssid[6];
};

// ================= FILESYSTEM PATHS =================
const char *DT_LOG_FILE_BIN = "/dt_log.bin";
const char *RELAY_LOG_FILE_BIN = "/relay_log.bin";

const char *DT_OFFSET_FILE = "/dt_offset.txt";
const char *RELAY_OFFSET_FILE = "/relay_offset.txt";

const char *DT_SEQ_FILE = "/dt_seq.txt";

// ================= BUFFER & PARSER =================
#define BUF_SIZE 4096
char gpsBuf[BUF_SIZE];
int gpsBufLen = 0;
int gpsBrace = 0;
bool gpsCollecting = false;
unsigned long gpsStartJson = 0;

// ================= STATE & TIMERS =================
constexpr uint32_t SEQ_PERSIST_LEASE = 16;
uint32_t dtSeq = 0;
uint32_t dtSeqPersisted = 0;
bool excaTransferBusy = false;
bool busy = false;

unsigned long lastCompact = 0;
unsigned long ledGpsTimer = 0;

const unsigned long EXCA_SCAN_INTERVAL = 10000;
const unsigned long INTERNET_INTERVAL = 10000;
const unsigned long COMPACT_INTERVAL = 1800000;
const int MAX_UPLOAD_CHUNK_RECORDS = 100;

// ================= HARDWARE HEALTH & RECOVERY =================
int sdErrorCount = 0;
bool sdReady = false;

// ================= ACK STATE =================
String ackTopic = "";
String expectedAckMsgId = "";
String lastAckMsgId = "";
bool ackReceived = false;

// ================= STATS =================
uint32_t statGpsLogged = 0;
uint32_t statExcaRelayed = 0;
uint32_t statMqttSent = 0;
uint32_t statChunksUploaded = 0;

// ================= IGNITION STATE =================
enum RecordState { REC_IDLE, REC_ACTIVE, REC_COOLDOWN };
RecordState recordState = REC_IDLE;
unsigned long ignOffTime = 0;
const unsigned long IGN_COOLDOWN_MS = 30000;

unsigned long ledRecLastToggle = 0;
bool ledRecOn = false;

// Forward Declarations
void handleDTGps();
bool publishBinaryWithAck(const TelemetryPacketBinary &pkt, int maxRetries = 2);

NetworkRetry internetRetry;
bool networkSwitching = false;
bool isInternetWifi();
void serviceNetworkWait();
NetworkRetry relayRetry;
uint32_t relayBatchesThisSession = 0;

// ================= DEBUG LOGGER =================
void logMsg(String s) {
  Serial.print("[");
  Serial.print(millis());
  Serial.print("] ");
  Serial.println(s);
}

#include "sd_safe_storage.h"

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

#include "relay_transfer_storage.h"

// ================= INIT & AUTO-RECOVERY SD =================
bool initStorage() {
  SD.end();
  delay(50);
  if (!SD.begin(SD_CS)) {
    logMsg("❌ SD fail (Periksa Micro SD)");
    sdReady = false;
    return false;
  }

  sdReady = false;
  if (!storageRecoverCompaction() || !recoverRelayTransfer() ||
      !ensureUintFile(DT_OFFSET_FILE) || !ensureUintFile(RELAY_OFFSET_FILE) ||
      !storageRepairTail(DT_LOG_FILE_BIN) ||
      !storageRepairTail(RELAY_LOG_FILE_BIN) ||
      !storageCleanupCompactionWork(DT_LOG_FILE_BIN, "/dt_tmp.bin") ||
      !storageCleanupCompactionWork(RELAY_LOG_FILE_BIN, "/relay_tmp.bin") ||
      !storageEnsureSequence(DT_SEQ_FILE, DT_LOG_FILE_BIN)) {
    storageFault("init/recovery");
    return false;
  }

  if (!storageReadUint(DT_SEQ_FILE, dtSeq)) { storageFault("sequence recovery"); return false; }
  dtSeqPersisted = dtSeq;

  sdErrorCount = 0;
  sdReady = true;
  logMsg("✅ SD ready [DT BINARY MODE], seq=" + String(dtSeq));
  return true;
}

void checkSDHealth() {
  if (sdErrorCount >= 3 || !sdReady) {
    logMsg("🔄 [Self-Healing] Mencoba re-mount Micro SD...");
    if (initStorage()) {
      logMsg("✨ Micro SD berhasil dipulihkan!");
    } else {
      sdErrorCount = 3;
    }
  }
}

bool appendBinaryRecord(const char *path, const TelemetryPacketBinary &pkt) {
  if (!sdReady) return false;
  if (!storageAppendPacket(path, pkt)) {
    storageFault("append GPS record");
    return false;
  }
  sdErrorCount = 0;
  return true;
}

// ================= NVS DEVICE ID CONFIG =================
void loadDeviceID() {
  Preferences p;
  if (p.begin("device_cfg", true)) {
    String savedId = p.getString("unit_id", DEFAULT_DT_ID);
    savedId.trim();
    if (savedId.length() > 0 && savedId.length() < sizeof(DT_ID)) {
      strncpy(DT_ID, savedId.c_str(), sizeof(DT_ID) - 1);
      DT_ID[sizeof(DT_ID) - 1] = '\0';
    }
    p.end();
  }
}

void saveDeviceID(const String &newId) {
  String clean = newId;
  clean.trim();
  clean.toUpperCase();
  if (clean.length() == 0 || clean.length() >= sizeof(DT_ID)) return;

  Preferences p;
  if (p.begin("device_cfg", false)) {
    p.putString("unit_id", clean);
    p.end();
    strncpy(DT_ID, clean.c_str(), sizeof(DT_ID) - 1);
    DT_ID[sizeof(DT_ID) - 1] = '\0';
    logMsg("💾 Unit ID updated in NVS: " + String(DT_ID));
  }
}

// ================= WEB CONFIG PORTAL (CAPTIVE PORTAL) =================
WebServer configServer(80);
DNSServer dnsServer;

void handlePortalRoot() {
  otaPortalTouch();
  String html = F("<!DOCTYPE html><html><head><meta charset='UTF-8'><meta name='viewport' content='width=device-width,initial-scale=1.0'>"
                  "<title>Setting & OTA Dump Truck</title>"
                  "<style>"
                  "body{font-family:sans-serif;background:#0f172a;color:#f8fafc;padding:16px;text-align:center;}"
                  ".box{background:#1e293b;border-radius:12px;padding:20px;max-width:380px;margin:auto;box-shadow:0 4px 20px rgba(0,0,0,0.4);}"
                  "h2{margin-bottom:4px;color:#38bdf8;font-size:19px;}"
                  "p{font-size:12px;color:#94a3b8;margin-bottom:16px;}"
                  ".cur{background:#334155;padding:8px 12px;border-radius:8px;font-weight:bold;margin-bottom:16px;font-size:15px;color:#38bdf8;}"
                  ".card{background:#0f172a;border:1px solid #334155;border-radius:8px;padding:14px;margin-bottom:14px;text-align:left;}"
                  ".card-title{font-size:12px;font-weight:bold;color:#cbd5e1;margin-bottom:8px;text-transform:uppercase;}"
                  "input[type=text]{width:100%;box-sizing:border-box;padding:10px;border-radius:6px;border:1px solid #475569;background:#1e293b;color:#fff;font-size:15px;text-transform:uppercase;text-align:center;font-weight:bold;margin-bottom:12px;}"
                  "input[type=file]{width:100%;box-sizing:border-box;padding:8px;border-radius:6px;border:1px dashed #475569;background:#1e293b;color:#94a3b8;font-size:12px;margin-bottom:12px;}"
                  "button{width:100%;padding:11px;border:none;border-radius:6px;font-size:14px;font-weight:bold;cursor:pointer;transition:0.2s;}"
                  ".btn-blue{background:#0284c7;color:#fff;}.btn-blue:hover{background:#0369a1;}"
                  ".btn-green{background:#10b981;color:#fff;}.btn-green:hover{background:#059669;}"
                  "#prg{display:none;width:100%;background:#334155;border-radius:4px;overflow:hidden;margin-top:10px;height:18px;position:relative;}"
                  "#bar{width:0%;height:100%;background:#10b981;transition:width 0.2s;}"
                  "#txt{position:absolute;width:100%;text-align:center;font-size:11px;line-height:18px;color:#fff;font-weight:bold;top:0;left:0;}"
                  "</style></head><body><div class='box'>"
                  "<h2>🚚 DUMP TRUCK EDGE</h2>"
                  "<p>Kutai Mining GPS Telemetry</p>"
                  "<div class='cur'>ID Saat Ini: ");
  html += String(DT_ID);
  html += F("</div>"
            "<div class='card'>"
            "<div class='card-title'>🏷️ Ganti ID Unit</div>"
            "<form method='POST' action='/save'>"
            "<input type='text' name='id' maxlength='7' placeholder='contoh: DT584' required>"
            "<button type='submit' class='btn-blue'>💾 SIMPAN & REBOOT</button>"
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
    if (newId.length() > 0 && newId.length() < sizeof(DT_ID)) {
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
  digitalWrite(LED_GPS, HIGH);
  digitalWrite(LED_EXCA, HIGH);
  digitalWrite(LED_MQTT, HIGH);
  digitalWrite(LED_REC, HIGH);

  WiFi.disconnect(true, true);
  delay(200);
  WiFi.mode(WIFI_AP);

  String apName = "SETTING_" + String(DT_ID);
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
#if LED_GPS == LED_MQTT
    digitalWrite(LED_GPS, blinkOn ? HIGH : LOW);
#else
    digitalWrite(LED_GPS, blinkOn ? HIGH : LOW);
    digitalWrite(LED_MQTT, blinkOn ? LOW : HIGH);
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
bool parseDTGpsToBinary(const char *json, TelemetryPacketBinary &pkt) {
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
  if (err)
    return false;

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
  if (dtSeq == UINT32_MAX) return false;
  uint32_t nextSeq = dtSeq + 1;
  if (nextSeq > dtSeqPersisted) {
    uint32_t leaseTarget = (UINT32_MAX - dtSeq < SEQ_PERSIST_LEASE)
                               ? UINT32_MAX
                               : dtSeq + SEQ_PERSIST_LEASE;
    if (!writeUint(DT_SEQ_FILE, leaseTarget)) return false;
    dtSeqPersisted = leaseTarget;
  }
  dtSeq = nextSeq;

  initBinaryPacket(pkt, DT_ID, dtSeq);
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

// ================= GPS SERIAL HANDLER =================
static unsigned long lastValidPktTime = 0;
static unsigned long lastGpsByteTime = 0;
static uint32_t gpsByteCount = 0;
static unsigned long lastDiagLogTime = 0;
static unsigned long lastUartRecoveryTime = 0;
static bool firstByteLogged = false;
static bool firstValidPktLogged = false;

void resetGpsParser() {
  gpsBufLen = 0;
  gpsBrace = 0;
  gpsCollecting = false;
}

void initSerial2() {
  Serial2.setRxBufferSize(2048);
  Serial2.begin(GPS_BAUD);
  Serial2.setPins(GPS_RX, GPS_TX);
  delay(1500);
  unsigned long tFlush = millis();
  while (Serial2.available() && millis() - tFlush < 500) {
    Serial2.read();
  }
  logMsg("🔌 [UART] Serial2 initialized RX=" + String(GPS_RX) + " TX=" +
         String(GPS_TX) + " @" + String(GPS_BAUD) + " (buffer flushed)");
}

void handleDTGps() {
  while (Serial2.available()) {
    char c = Serial2.read();
    lastGpsByteTime = millis();
    gpsByteCount++;

    if (!firstByteLogged) {
      firstByteLogged = true;
      logMsg("📡 [UART] First RX byte received from GPS!");
    }

    if (!gpsCollecting) {
      if (c == '{') {
        gpsCollecting = true;
        gpsBrace = 1;
        gpsBufLen = 0;
        gpsBuf[gpsBufLen++] = c;
        gpsStartJson = millis();
      }
      continue;
    }

    if (gpsBufLen < BUF_SIZE - 1) {
      gpsBuf[gpsBufLen++] = c;
    } else {
      resetGpsParser();
      continue;
    }

    if (c == '{')
      gpsBrace++;
    if (c == '}')
      gpsBrace--;

    if (gpsBrace == 0) {
      gpsBuf[gpsBufLen] = '\0';

      TelemetryPacketBinary pkt;
      bool parsed = parseDTGpsToBinary(gpsBuf, pkt);
      // Release this completed frame before ACK waits service more GPS bytes.
      resetGpsParser();
      if (parsed) {
        lastValidPktTime = millis();
        if (!firstValidPktLogged) {
          firstValidPktLogged = true;
          logMsg("✨ [UART] First valid telemetry packet received!");
        }
        uint32_t dtOff = readUint(DT_OFFSET_FILE, 0);
        uint32_t sizeBefore = 0;
        File fCheck = SD.open(DT_LOG_FILE_BIN, FILE_READ);
        if (fCheck) {
          sizeBefore = fCheck.size();
          fCheck.close();
        }
        bool backlogClean = (dtOff == sizeBefore) &&
                            (sizeBefore % sizeof(TelemetryPacketBinary) == 0);
        // ACK may only advance past this record, even if more are appended.
        const uint32_t recordEnd = sizeBefore + sizeof(TelemetryPacketBinary);
        bool recordStored = false;

        // 1. Simpan binary struct ke SD
        if (appendBinaryRecord(DT_LOG_FILE_BIN, pkt)) {
          recordStored = true;
          statGpsLogged++;
          digitalWrite(LED_GPS, HIGH);
          ledGpsTimer = millis();

          uint32_t curSize = 0;
          File fc = SD.open(DT_LOG_FILE_BIN, FILE_READ);
          if (fc) {
            curSize = fc.size();
            fc.close();
          }
          uint32_t pendingBytes = (curSize > dtOff) ? (curSize - dtOff) : 0;
          float pendingMB = pendingBytes / (1024.0 * 1024.0);
          uint32_t pendingRecords =
              pendingBytes / sizeof(TelemetryPacketBinary);
          logMsg("📍 [BIN] DT logged #" + String(statGpsLogged) +
                 " | Backlog: " + String(pendingMB, 3) + " MB (" +
                 String(pendingRecords) + " records)");
        }

        // 2. Real-time direct binary MQTT publish
        if (!busy && !excaTransferBusy && recordStored && backlogClean &&
            !networkSwitching && isInternetWifi() && mqtt.connected()) {
          busy = true;
          if (publishBinaryWithAck(pkt, 2) && sdReady) {
            bool checkpointed = writeUint(DT_OFFSET_FILE, recordEnd);
            logMsg(checkpointed ? "⚡ MQTT ACK and SD checkpoint confirmed (DT)" :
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
  if (gpsCollecting && (millis() - gpsStartJson > 2000)) {
    logMsg("⚠️ GPS parse timeout (>2s), resyncing parser...");
    resetGpsParser();
  }

  // 2. Periodic UART Health Monitoring & Diagnostic Logger (tiap 30 detik)
  unsigned long now = millis();
  if (now - lastDiagLogTime >= 30000) {
    lastDiagLogTime = now;
    if (gpsByteCount > 0) {
      logMsg("📊 [UART Health] Total RX bytes=" + String(gpsByteCount) +
             ", last RX " + String((now - lastGpsByteTime) / 1000) +
             "s ago, last valid pkt " +
             (lastValidPktTime > 0
                  ? String((now - lastValidPktTime) / 1000) + "s ago"
                  : "never"));
    } else {
      logMsg("⚠️ [UART Health] No serial bytes received yet after " +
             String(now / 1000) + "s of boot");
    }
  }

  // 3. Low-Level UART Hardware Recovery jika TIDAK ADA RX BYTES sama sekali
  // Grace period 10 detik pertama boot; recovery interval tiap 15 detik jika
  // mati
  if (gpsByteCount == 0 || (now - lastGpsByteTime > 15000)) {
    if (now >= 10000 && (now - lastUartRecoveryTime >= 15000)) {
      lastUartRecoveryTime = now;
      logMsg("🔄 [UART Recovery] No RX bytes detected (silence >15s). "
             "Restarting Serial2...");
      Serial2.end();
      delay(50);
      resetGpsParser();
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
  handleDTGps();
  busy = wasBusy;
}

void serviceNetworkWait() {
  handleDTGps();
  if (isInternetWifi() && mqtt.connected()) mqtt.loop();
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

  String clientId = String(DT_ID);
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
      if (String(st) == "ok" && expectedAckMsgId.length() > 0 &&
          expectedAckMsgId == id) {
        lastAckMsgId = expectedAckMsgId;
        ackReceived = true;
      }
    }
  });

  if (mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASS)) {
    ackTopic = "kutai/fleet/ack_binary/+";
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

bool publishBinaryWithAck(const TelemetryPacketBinary &pkt, int maxRetries) {
  String msgId = getPacketUID(pkt);
  struct ScopedExpectedAck {
    String &slot;
    ScopedExpectedAck(String &s, const String &v) : slot(s) { slot = v; }
    ~ScopedExpectedAck() { slot = ""; }
  } expectedGuard(expectedAckMsgId, msgId);

  for (int attempt = 1; attempt <= maxRetries; attempt++) {
    esp_task_wdt_reset();
    if (!mqtt.connected()) {
      if (!connectMQTT())
        return false;
    }

    ackReceived = false;
    lastAckMsgId = "";

    if (!mqtt.publish(MQTT_BINARY_TOPIC, (const uint8_t *)&pkt, sizeof(pkt))) {
      logMsg("❌ Binary Publish error");
      return false;
    }

    // Blink LED on publish
    digitalWrite(LED_GPS, HIGH);
    ledGpsTimer = millis();

    statMqttSent++;
    unsigned long t0 = millis();
    while (millis() - t0 < 2000) {
      esp_task_wdt_reset();
      handleDTGps();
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
  struct ScopedExpectedAck {
    String &slot;
    ScopedExpectedAck(String &s, const String &v) : slot(s) { slot = v; }
    ~ScopedExpectedAck() { slot = ""; }
  } expectedGuard(expectedAckMsgId, lastMsgId);

  for (int attempt = 1; attempt <= maxRetries; attempt++) {
    esp_task_wdt_reset();
    handleDTGps();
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
    digitalWrite(LED_GPS, HIGH);
    ledGpsTimer = millis();

    statMqttSent += count;
    unsigned long t0 = millis();
    while (millis() - t0 < 3000) {
      esp_task_wdt_reset();
      handleDTGps();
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

// ================= QUEUE PUBLISHER (BULK BATCH) =================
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
    handleDTGps();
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
    sentCount += validInBatch;
  }

  f.close();
  statChunksUploaded++;
  logMsg("✅ Binary Chunk published: " + String(sentCount) + " records");
  return true;
}

// Publish committed batch files with the existing MQTT format and ACK logic.
// Each file has its own offset so a reset cannot apply one batch's ACK to another.
String nextRelayBatchPath() {
  if (!sdReady) return "";
  File dir = SD.open(RELAY_BATCH_DIR, FILE_READ);
  if (!dir) { storageFault("relay directory read"); return ""; }
  String path;
  File entry = dir.openNextFile();
  while (entry) {
    if (!entry.isDirectory() && String(entry.name()).endsWith(".bin")) {
      path = String(entry.path()); entry.close(); break;
    }
    entry.close(); entry = dir.openNextFile();
  }
  dir.close(); return path;
}

bool publishRelayBatchFiles() {
  if (!sdReady || !recoverRelayTransfer()) return false;
  String path = nextRelayBatchPath();
  if (!path.length()) return sdReady;
  String offsetPath = path + ".off";
  if (!publishBinaryQueueChunk(path.c_str(), offsetPath.c_str(), NETWORK_UPLOAD_RECORDS)) return false;
  File f = SD.open(path.c_str(), FILE_READ);
  if (!f) { storageFault("relay batch completion read"); return false; }
  uint32_t size = f.size(); f.close();
  uint32_t offset = readUint(offsetPath.c_str(), 0);
  if (!sdReady) return false;
  if (offset < size) return true;  // Progress, not completion; retain this file.
  if (offset != size || !SD.remove(path.c_str())) { storageFault("relay batch removal"); return false; }
  if (SD.exists(offsetPath.c_str()) && !SD.remove(offsetPath.c_str())) {
    storageFault("completed batch offset cleanup"); return false;
  }
  return true;
}

// ================= FAIR BACKLOG DRAIN ROUTINE =================
bool hasUploadBacklog() {
  return queueHasPending(DT_LOG_FILE_BIN, DT_OFFSET_FILE) ||
         queueHasPending(RELAY_LOG_FILE_BIN, RELAY_OFFSET_FILE) ||
         nextRelayBatchPath().length() > 0;
}

bool tryInternetAndPublishAll() {
  if (!sdReady || !recoverRelayTransfer() || !connectKnownInternet() || !connectMQTT()) return false;
  static uint8_t nextSource = 0;
  for (uint8_t n = 0; n < 3; ++n) {
    uint8_t source = (nextSource + n) % 3;
    if (source == 0 && queueHasPending(DT_LOG_FILE_BIN, DT_OFFSET_FILE)) {
      nextSource = 1;
      return publishBinaryQueueChunk(DT_LOG_FILE_BIN, DT_OFFSET_FILE, NETWORK_UPLOAD_RECORDS);
    }
    if (source == 1 && queueHasPending(RELAY_LOG_FILE_BIN, RELAY_OFFSET_FILE)) {
      nextSource = 2;
      return publishBinaryQueueChunk(RELAY_LOG_FILE_BIN, RELAY_OFFSET_FILE, NETWORK_UPLOAD_RECORDS);
    }
    if (source == 2 && nextRelayBatchPath().length()) {
      nextSource = 0;
      return publishRelayBatchFiles();
    }
    if (!sdReady) return false;
  }
  return true;
}

// ================= EXCA P2P HARVESTER =================
bool isExcaSSID(const String &ssid) {
  return ssid.startsWith("EXCA") && ssid.endsWith("_DATA");
}

String findBestExcaSSID() {
  int n = cooperativeWifiScan(4000);
  if (n <= 0) {
    WiFi.scanDelete();
    return "";
  }

  String bestSSID = "";
  int bestRSSI = -1000;
  const int MIN_EXCA_RSSI = -82; // Hanya konek jika sinyal cukup kuat & dekat

  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    int r = WiFi.RSSI(i);
    if (isExcaSSID(s) && r > bestRSSI) {
      bestSSID = s;
      bestRSSI = r;
    }
  }

  WiFi.scanDelete();

  if (bestRSSI < MIN_EXCA_RSSI) {
    return "";
  }

  logMsg("🎯 Best EXCA target: " + bestSSID + " (RSSI: " + String(bestRSSI) +
         " dBm)");
  return bestSSID;
}

bool connectExca(const String &ssid) {
  NetworkSwitchGuard switching(networkSwitching);
  disconnectStation();
  WiFi.setSleep(false);
  WiFi.begin(ssid.c_str(), EXCA_PASS);
  uint32_t start = millis();
  while (networkRemaining(millis(), start, 6000)) {
    if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == ssid) return true;
    esp_task_wdt_reset(); serviceNetworkWait(); delay(10);
  }
  disconnectStation();
  return false;
}

bool waitTcpLine(WiFiClient &client, String &out, unsigned long timeoutMs) {
  return readNetworkLine(client, out, timeoutMs, handleDTGps);
}

ExcaBatchResult transferOneExcaBatch(unsigned long sessionStart) {
  unsigned long batchStarted = millis();
  if (!sdReady || !recoverRelayTransfer()) return EXCA_BATCH_STORAGE_ERROR;

  // 2. Gunakan Gateway IP aktual dari AP (fallback ke excaIP)
  IPAddress targetIP = WiFi.gatewayIP();
  if (targetIP[0] == 0) {
    targetIP = excaIP;
  }
  logMsg("🔌 Opening TCP to EXCA at " + targetIP.toString() + ":" +
         String(EXCA_PORT) + "...");

  WiFiClient client;
  bool connected = false;

  // At most three TCP attempts within the remaining relay-session budget.
  for (int attempt = 1; attempt <= 3; attempt++) {
    esp_task_wdt_reset();
    handleDTGps();
    uint32_t remaining = networkRemaining(millis(), sessionStart, RELAY_SESSION_BUDGET_MS);
    if (!remaining) return EXCA_BATCH_TIMEOUT;
    if (client.connect(targetIP, EXCA_PORT, min(remaining, NETWORK_TCP_CONNECT_MS))) {
      connected = true;
      break;
    }
    logMsg("⚠️ EXCA TCP retry #" + String(attempt));
    if (attempt < 3) {
      uint32_t pause = millis();
      while (networkRemaining(millis(), pause, 100) &&
             networkRemaining(millis(), sessionStart, RELAY_SESSION_BUDGET_MS)) {
        esp_task_wdt_reset(); handleDTGps(); delay(5);
      }
    }
  }

  if (!connected) {
    logMsg("❌ EXCA TCP fail (cannot reach " + targetIP.toString() + ":" +
           String(EXCA_PORT) + ")");
    return EXCA_BATCH_FAILED;
  }

  logMsg("✅ EXCA TCP connected, sending HELLO_BATCH_V1...");
  client.println("HELLO_BATCH_V1");
  String line;
  uint32_t remaining = networkRemaining(millis(), sessionStart, RELAY_SESSION_BUDGET_MS);
  if (!waitTcpLine(client, line, remaining)) { client.stop(); return EXCA_BATCH_TIMEOUT; }
  if (line == "NO_DATA") { client.stop(); return EXCA_BATCH_EMPTY; }
  if (line == "BUSY") { client.stop(); return EXCA_BATCH_BUSY; }
  if (line == "STORAGE_ERROR") { client.stop(); return EXCA_BATCH_STORAGE_ERROR; }
  if (line != "READY_BATCH_V1") { client.stop(); return EXCA_BATCH_PROTOCOL_ERROR; }

  client.println("GET_BIN");
  remaining = networkRemaining(millis(), sessionStart, RELAY_SESSION_BUDGET_MS);
  if (!waitTcpLine(client, line, remaining)) { client.stop(); return EXCA_BATCH_TIMEOUT; }
  if (line == "NO_DATA") { client.stop(); return EXCA_BATCH_EMPTY; }
  if (line == "STORAGE_ERROR") { client.stop(); return EXCA_BATCH_STORAGE_ERROR; }

  uint32_t startOffset = 0, totalSize = 0;
  if (!parseBinaryTransferStart(line.c_str(), sizeof(TelemetryPacketBinary),
                                startOffset, totalSize) ||
      totalSize - startOffset > RELAY_BATCH_BYTES) {
    logMsg("❌ Invalid EXCA transfer header");
    client.stop();
    return EXCA_BATCH_PROTOCOL_ERROR;
  }
  uint32_t totalToReceive = totalSize - startOffset;
  logMsg("📥 EXCA Binary Sync: " + String(totalToReceive) + " bytes (" +
         String(totalToReceive / sizeof(TelemetryPacketBinary)) + " records)");

  const char *tempPath = RELAY_RECEIVE_FILE;
  if (SD.exists(tempPath) && !SD.remove(tempPath)) {
    client.stop();
    return EXCA_BATCH_STORAGE_ERROR;
  }
  File tempFile = SD.open(tempPath, FILE_WRITE);
  if (!tempFile) {
    client.stop();
    return EXCA_BATCH_STORAGE_ERROR;
  }

  uint8_t buffer[1024];
  uint32_t bytesReceived = 0;
  unsigned long lastAct = millis();
  bool success = true;
  ExcaBatchResult failure = EXCA_BATCH_TIMEOUT;

  while (bytesReceived < totalToReceive) {
    esp_task_wdt_reset();
    handleDTGps();
    if (!sdReady) { failure = EXCA_BATCH_STORAGE_ERROR; success = false; break; }

    if (millis() - lastAct > 8000 ||
        millis() - sessionStart >= RELAY_SESSION_BUDGET_MS) {
      success = false;
      break;
    }
    int avail = client.available();
    if (avail > 0) {
      int toRead = min((uint32_t)avail, (uint32_t)sizeof(buffer));
      toRead = min((uint32_t)toRead, totalToReceive - bytesReceived);
      int bytesRead = client.read(buffer, toRead);
      if (bytesRead > 0) {
        if (tempFile.write(buffer, bytesRead) != (size_t)bytesRead) {
          storageFault("relay receive short write");
          failure = EXCA_BATCH_STORAGE_ERROR;
          success = false;
          break;
        }
        bytesReceived += bytesRead;
        lastAct = millis();
      }
    } else {
      if (!client.connected() || millis() - lastAct > 8000) {
        success = false;
        break;
      }
      delay(2);
    }
  }

  tempFile.flush();
  tempFile.close();

  if (success && sdReady && bytesReceived == totalToReceive &&
      commitReceivedRelay(totalToReceive) && sdReady) {
    // ACK only after the complete, CRC-checked queue has been installed.
    String ack = "ACK " + String(totalSize);
    bool ackSent = client.println(ack) == ack.length() + 2;
    bool offsetConfirmed = ackSent && waitTcpLine(client, line, 1500) &&
        line == "COMMITTED_BIN " + String(totalSize);
    client.stop();
    if (offsetConfirmed) {
      statExcaRelayed++;
      logMsg("✅ Relay batch committed at both units: end=" + String(totalSize) +
             " bytes=" + String(totalToReceive) +
             " elapsed_ms=" + String(millis() - batchStarted));
    }
    // If ACK/confirmation is lost, the receipt suppresses the next retry.
    return offsetConfirmed ? EXCA_BATCH_COMMITTED : EXCA_BATCH_TIMEOUT;
  }

  logMsg("❌ EXCA transfer not committed; no ACK sent");
  client.stop();
  // Recovery needs the staged data if a transaction is already durable.
  if (!SD.exists(RELAY_JOURNAL_FILE)) SD.remove(tempPath);
  return success ? EXCA_BATCH_STORAGE_ERROR : failure;
}

ExcaBatchResult transferFromExcaBinary() {
  relayBatchesThisSession = 0;
  if (!sdReady || !recoverRelayTransfer()) return EXCA_BATCH_STORAGE_ERROR;
  delay(400);  // Settle Wi-Fi once, not once per batch.
  unsigned long sessionStart = millis();
  for (uint32_t count = 0; count < RELAY_SESSION_MAX_BATCHES; ++count) {
    if (millis() - sessionStart >= RELAY_SESSION_BUDGET_MS) break;
    ExcaBatchResult result = transferOneExcaBatch(sessionStart);
    if (result != EXCA_BATCH_COMMITTED) return result;
    ++relayBatchesThisSession;
    // Give the EXCA main loop time to close its previous client.
    delay(10);
  }
  return relayBatchesThisSession ? EXCA_BATCH_COMMITTED : EXCA_BATCH_TIMEOUT;
}

// ================= COMPACTION =================
bool compactBinaryQueueFile(const char *logPath, const char *offsetPath,
                            const char *tempPath) {
  if (!sdReady) return false;
  uint32_t offset = readUint(offsetPath, 0);
  if (!sdReady) return false;
  if (offset % sizeof(TelemetryPacketBinary)) { storageFault("unaligned compaction offset"); return false; }
  if (offset < 4096) return true;
  uint32_t target = 0;
  bool wasBusy = busy;
  busy = true;
  bool ok = storageCompactQueue(logPath, tempPath, offsetPath, nullptr,
                                 offset, &target, handleDTGps, sdReady);
  busy = wasBusy;
  if (!ok) storageFault("compaction requires recovery");
  else logMsg("✅ SD compaction committed: " + String(logPath));
  return ok;
}

void updateLedRec() {
  // DINONAKTIFKAN agar tidak bentrok dengan kedipan data masuk/publish
  // Biarkan LED hanya berkedip saat ada data GPS masuk dan saat publish MQTT
}

// ================= SETUP =================
void setup() {
  Serial.begin(115200);
  delay(1000);

  logMsg("=== GPSTAMBANG DT V2 BATCH_V1 START ===");

  // 1. Baca Device ID dari NVS
  loadDeviceID();
  logMsg("🏷️ Loaded Unit ID: " + String(DT_ID));

  // 2. Jika ID masih default (DTCONFIG), langsung otomatis buka Hotspot Setting
  if (strcmp(DT_ID, DEFAULT_DT_ID) == 0) {
    logMsg("⚠️ Unit ID masih default (DTCONFIG)! Otomatis membuka Config Portal...");
    launchConfigPortal();
  }

  // 3. Cek apakah tombol BOOT sedang ditekan untuk masuk Web Config Portal
  checkBootButtonTrigger();

  esp_task_wdt_config_t wdt_config = {.timeout_ms = WDT_TIMEOUT_SEC * 1000,
                                      .idle_core_mask = 0,
                                      .trigger_panic = true};
  esp_task_wdt_reconfigure(&wdt_config);
  logMsg("🐕 Watchdog configured: " + String(WDT_TIMEOUT_SEC) + "s");

  pinMode(LED_GPS, OUTPUT);
  pinMode(LED_EXCA, OUTPUT);
  pinMode(LED_MQTT, OUTPUT);
  pinMode(LED_REC, OUTPUT);

  // NYALAKAN LED DI AWAL BOOTING UNTUK INDIKASI
  digitalWrite(LED_GPS, HIGH);
  digitalWrite(LED_EXCA, HIGH);
  digitalWrite(LED_MQTT, HIGH);
  digitalWrite(LED_REC, HIGH);

  pinMode(GPS_RX, INPUT_PULLUP);
  initSerial2();

  mqtt.setBufferSize(4096);
  mqtt.setSocketTimeout(2);
  espClient.setService(serviceMqttIo);
  espClient.setConnectionTimeout(NETWORK_TCP_CONNECT_MS);

  initStorage();

  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  WiFi.setAutoReconnect(false);
  disconnectStation();

  // MATIKAN LED KETIKA SETUP SELESAI
  digitalWrite(LED_GPS, LOW);
  digitalWrite(LED_EXCA, LOW);
  digitalWrite(LED_MQTT, LOW);
  digitalWrite(LED_REC, LOW);

  // Watchdog task didaftarkan di paling akhir setup setelah semua inisialisasi
  // selesai
  esp_task_wdt_add(NULL);

  logMsg("✅ " + String(DT_ID) + " V2 READY (66B Packet, Relay Batch V1)");
}

// ================= LOOP =================
void loop() {
  esp_task_wdt_reset();

  // Cek tombol BOOT kapan saja saat operasional (jika ditekan dan ditahan 3 detik)
  if (digitalRead(PIN_BOOT_BTN) == LOW) {
    checkBootButtonTrigger();
  }

  handleDTGps();

  if (digitalRead(LED_GPS) == HIGH && millis() - ledGpsTimer > 100) {
    digitalWrite(LED_GPS, LOW);
  }

  updateLedRec();

  if (recordState == REC_COOLDOWN && millis() - ignOffTime >= IGN_COOLDOWN_MS) {
    recordState = REC_IDLE;
    logMsg("⏹️ -> IDLE (cooldown 30s selesai)");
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

  // One acknowledged batch per upload turn; backlog requests a fast next turn.
  static uint8_t consecutiveMqttFails = 0;
  if (!busy && !excaTransferBusy && sdReady && internetRetry.due(now)) {
    busy = true;
    bool ok = tryInternetAndPublishAll();
    busy = false;
    now = millis();
    if (!sdReady) {
      consecutiveMqttFails = 0;
      internetRetry.success(now, 1000);
    } else if (ok) {
      consecutiveMqttFails = 0;
      internetRetry.success(now, hasUploadBacklog() ? NETWORK_DRAIN_INTERVAL_MS : NETWORK_IDLE_INTERVAL_MS);
    } else if (!isInternetWifi()) {
      consecutiveMqttFails = 0;
      internetRetry.success(now, NETWORK_IDLE_INTERVAL_MS + random(0, 2001));
    } else {
      consecutiveMqttFails++;
      int rssi = WiFi.RSSI();
      if (rssi < NETWORK_STICKY_RSSI_THRESHOLD || consecutiveMqttFails >= 2) {
        logMsg("⚠️ Sticky/weak gateway AP (RSSI=" + String(rssi) +
               " dBm, fails=" + String(consecutiveMqttFails) +
               "), disconnecting to roam...");
        skipWifiCacheOnce = true;
        disconnectStation();
        consecutiveMqttFails = 0;
        internetRetry.success(now, 1000);
      } else {
        internetRetry.fail(now, random(0, 2001));
      }
    }
  }

  now = millis();
  if (!busy && !excaTransferBusy && sdReady && relayRetry.due(now) &&
      !(isInternetWifi() && hasUploadBacklog())) {
    bool restoreGateway = isInternetWifi();
    excaTransferBusy = true;
    String ssid = findBestExcaSSID();
    relayBatchesThisSession = 0;
    ExcaBatchResult result = EXCA_BATCH_NO_AP;
    if (ssid.length()) {
      digitalWrite(LED_EXCA, HIGH);
      result = connectExca(ssid) ? transferFromExcaBinary() : EXCA_BATCH_FAILED;
      disconnectStation();
      digitalWrite(LED_EXCA, LOW);
      if (restoreGateway) internetRetry.requestNow(millis());
    }
    excaTransferBusy = false;
    now = millis();
    if (relayResultOk(result)) relayRetry.success(now, result == EXCA_BATCH_EMPTY ? 15000 : EXCA_SCAN_INTERVAL);
    else if (result == EXCA_BATCH_BUSY) relayRetry.success(now, random(4000, 8001));
    else relayRetry.fail(now, random(0, 2001));
    logMsg("Relay result=" + String(relayResultName(result)) + " batches=" + String(relayBatchesThisSession) +
           " retry_ms=" + String(relayRetry.wait));
  }

  if (recordState == REC_IDLE && WiFi.status() != WL_CONNECTED) {
    WiFi.setSleep(true);
    delay(10);
  } else {
    WiFi.setSleep(false);
  }

  now = millis();
  if (now - lastCompact >= COMPACT_INTERVAL) {
    lastCompact = now;
    compactBinaryQueueFile(DT_LOG_FILE_BIN, DT_OFFSET_FILE, "/dt_tmp.bin");
    if (sdReady && recoverRelayTransfer()) {
      compactBinaryQueueFile(RELAY_LOG_FILE_BIN, RELAY_OFFSET_FILE,
                             "/relay_tmp.bin");
    }
  }

  if (ESP.getFreeHeap() < HEAP_MIN_BYTES) {
    logMsg("❌ Heap kritis: " + String(ESP.getFreeHeap()) +
           " bytes, RESTARTING...");
    delay(1000);
    ESP.restart();
  }

  delay(2);
}
