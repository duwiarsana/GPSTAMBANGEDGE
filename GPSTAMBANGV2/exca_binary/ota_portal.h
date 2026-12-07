#ifndef GPS_OTA_PORTAL_H
#define GPS_OTA_PORTAL_H
#include <atomic>
#include <esp_http_server.h>
#include <esp_ota_ops.h>
#if __has_include(<mbedtls/sha256.h>)
#include <mbedtls/sha256.h>
struct OtaSha256 {
  mbedtls_sha256_context ctx;
  void init() { mbedtls_sha256_init(&ctx); }
  bool start() { return mbedtls_sha256_starts(&ctx, 0) == 0; }
  bool update(const uint8_t *p, size_t n) { return mbedtls_sha256_update(&ctx, p, n) == 0; }
  bool finish(uint8_t *out) { return mbedtls_sha256_finish(&ctx, out) == 0; }
  void free() { mbedtls_sha256_free(&ctx); }
};
#else
#include <psa/crypto.h>
struct OtaSha256 {
  psa_hash_operation_t op;
  bool active;
  void init() { op = psa_hash_operation_init(); active = false; }
  bool start() {
    if (psa_crypto_init() != PSA_SUCCESS) return false;
    op = psa_hash_operation_init();
    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) return false;
    active = true;
    return true;
  }
  bool update(const uint8_t *p, size_t n) {
    return active && psa_hash_update(&op, p, n) == PSA_SUCCESS;
  }
  bool finish(uint8_t *out) {
    if (!active) return false;
    size_t len = 0;
    psa_status_t st = psa_hash_finish(&op, out, 32, &len);
    active = false;
    return st == PSA_SUCCESS && len == 32;
  }
  void free() {
    if (active) {
      psa_hash_abort(&op);
      active = false;
    }
  }
};
#endif
#include "ota_image_gate.h"
#ifndef GPS_OTA_DEVICE_ROLE
#error Define GPS_OTA_DEVICE_ROLE as 1 (EXCA) or 2 (DT)
#endif
// Volatile access retains an independently inspectable marker in the image.
static const volatile OtaIdentity otaFirmwareIdentity = makeOtaIdentity(GPS_OTA_DEVICE_ROLE);
inline uint8_t otaDeviceRole() { return otaFirmwareIdentity.bytes[17]; }

constexpr uint32_t OTA_PORTAL_IDLE_MS = 180000;
constexpr uint32_t OTA_UPLOAD_IDLE_MS = 15000;
constexpr uint32_t OTA_UPLOAD_TOTAL_MS = 180000;
enum OtaPortalPhase { OTA_IDLE, OTA_UPLOADING, OTA_REBOOT, OTA_CLOSING };
std::atomic<int> otaPhase{OTA_IDLE};
std::atomic<bool> otaPortalOpen{false};
std::atomic<uint32_t> otaLastActivity{0}, otaRebootStarted{0};
httpd_handle_t otaHttpServer = nullptr;

inline void otaPortalTouch() { otaLastActivity.store(millis()); }
inline bool otaPortalBusy() { return otaPhase.load() != OTA_IDLE; }
inline bool otaReserveConfigSave() {
  int idle = OTA_IDLE;
  return otaPhase.compare_exchange_strong(idle, OTA_CLOSING);
}
inline uint32_t otaPartitionLimit() {
  const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
  const esp_partition_t *running = esp_ota_get_running_partition();
  return next && running && next->address != running->address ? next->size : 0;
}
inline void otaCors(httpd_req_t *req) {
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_hdr(req, "Connection", "close");
}
inline esp_err_t otaReply(httpd_req_t *req, const char *status, bool ok, const char *message) {
  otaCors(req); httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "application/json");
  char body[256];
  snprintf(body, sizeof(body), "{\"ok\":%s,\"state\":\"%s\",\"message\":\"%s\"}",
           ok ? "true" : "false", ok ? "accepted" : "failed", message);
  return httpd_resp_sendstr(req, body);
}
inline esp_err_t otaOptions(httpd_req_t *req) {
  otaCors(req);
  httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "POST, OPTIONS");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
  httpd_resp_set_hdr(req, "Access-Control-Max-Age", "600");
  return httpd_resp_send(req, nullptr, 0);
}
inline const char *otaImageMessage(OtaImageError error) {
  switch (error) {
    case OtaImageError::Identity: return "Jenis firmware salah atau penanda EXCA/DT tidak ditemukan.";
    case OtaImageError::Chip: return "Firmware bukan untuk chip ESP32 yang digunakan.";
    case OtaImageError::Checksum: return "Checksum firmware tidak cocok.";
    case OtaImageError::Size: return "Ukuran firmware tidak cocok atau file terpotong.";
    default: return "Image aplikasi tidak valid. Gunakan file .ino.bin V2, bukan merged/bootloader/partitions.";
  }
}

// Raw upload on a dedicated HTTP task: unlike multipart's per-byte timeout,
// a slow sender cannot prevent the total deadline or main portal loop running.
inline esp_err_t otaReceive(httpd_req_t *req) {
  if (!otaPortalOpen.load())
    return otaReply(req, "409 Conflict", false, "Portal sedang menutup atau menunggu restart.");
  int idle = OTA_IDLE;
  if (!otaPhase.compare_exchange_strong(idle, OTA_UPLOADING))
    return otaReply(req, "409 Conflict", false, "Upload lain masih berlangsung.");
  otaPortalTouch();
  uint32_t limit = otaPartitionLimit();
  size_t size = req->content_len;
  const char *status = "400 Bad Request", *message = nullptr;
  bool started = false, accepted = false;
  OtaSha256 sha;
  sha.init();
  if (!limit || size < 512 || size > limit || size > UINT32_MAX) {
    status = size > limit && limit ? "413 Payload Too Large" : "400 Bad Request";
    message = "Ukuran image tidak sesuai atau partisi OTA tidak tersedia.";
  } else {
    OtaImageGate gate(otaDeviceRole(), size);
    uint32_t begun = millis(), lastData = begun, received = 0;
    if (Update.isRunning()) Update.abort();
    if (!Update.begin(size, U_FLASH)) { status = "500 Internal Server Error"; message = "Tidak dapat memulai penulisan partisi OTA."; }
    else if (!sha.start()) { started = true; status = "500 Internal Server Error"; message = "Tidak dapat memulai pemeriksaan SHA-256."; }
    else {
      started = true;
      uint8_t buffer[1024];
      while (received < size && !message) {
        uint32_t now = millis();
        if (!otaPortalOpen.load() || uint32_t(now - begun) >= OTA_UPLOAD_TOTAL_MS ||
            uint32_t(now - lastData) >= OTA_UPLOAD_IDLE_MS) {
          status = "408 Request Timeout"; message = "Upload melewati batas waktu dan dibatalkan."; break;
        }
        size_t want = size - received;
        if (want > sizeof(buffer)) want = sizeof(buffer);
        int n = httpd_req_recv(req, (char *)buffer, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) { vTaskDelay(1); continue; }
        if (n <= 0) { message = "Koneksi upload terputus. Firmware belum diaktifkan."; break; }
        if (!gate.feed(buffer, n)) { message = otaImageMessage(gate.error()); break; }
        size_t hashBytes = 0;
        if (received < size - 32) {
          hashBytes = size - 32 - received;
          if (hashBytes > (size_t)n) hashBytes = n;
        }
        if (hashBytes && !sha.update(buffer, hashBytes)) {
          status = "500 Internal Server Error"; message = "Pemeriksaan SHA-256 gagal."; break;
        }
        if (Update.write(buffer, n) != (size_t)n) {
          status = "500 Internal Server Error"; message = "Penulisan flash gagal. Upload dibatalkan."; break;
        }
        received += n; lastData = millis(); otaPortalTouch();
        vTaskDelay(1);
      }
      uint8_t digest[32];
      if (!message && !gate.finish()) message = otaImageMessage(gate.error());
      if (!message && (!sha.finish(digest) || memcmp(digest, gate.imageDigest, 32)))
        message = "SHA-256 firmware tidak cocok. File mungkin rusak.";
      // No activation occurs before full length, role, layout and digest pass.
      if (!message && !Update.end(false)) {
        status = "500 Internal Server Error"; message = "Verifikasi akhir ESP32 gagal. Firmware tidak diaktifkan.";
      }
      if (!message) accepted = true;
    }
  }
  if (!accepted && started) Update.abort();
  sha.free();
  otaPortalTouch();
  if (accepted) {
    // Publish the reboot phase only after image activation succeeded.
    otaRebootStarted.store(millis());
  }
  otaPhase.store(accepted ? OTA_REBOOT : OTA_IDLE);
  return otaReply(req, accepted ? "200 OK" : status, accepted,
                  accepted ? "Firmware tervalidasi dan diterima; perangkat akan restart." :
                  (message ? message : "Upload gagal."));
}

inline bool otaStartService() {
  otaPortalTouch(); otaPhase.store(OTA_IDLE);
  otaPortalOpen.store(true);
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 81; config.ctrl_port = 32769;
  config.stack_size = 8192; config.max_open_sockets = 2;
  config.recv_wait_timeout = 2; config.send_wait_timeout = 2;
  if (httpd_start(&otaHttpServer, &config) != ESP_OK) {
    otaHttpServer = nullptr; otaPortalOpen.store(false); return false;
  }
  httpd_uri_t post{}; post.uri = "/update"; post.method = HTTP_POST; post.handler = otaReceive;
  httpd_uri_t options{}; options.uri = "/update"; options.method = HTTP_OPTIONS; options.handler = otaOptions;
  if (httpd_register_uri_handler(otaHttpServer, &post) != ESP_OK ||
      httpd_register_uri_handler(otaHttpServer, &options) != ESP_OK) {
    otaPortalOpen.store(false); httpd_stop(otaHttpServer); otaHttpServer = nullptr; return false;
  }
  return true;
}
inline void otaStopService() {
  otaPortalOpen.store(false); otaPhase.store(OTA_CLOSING);
  if (otaHttpServer) { httpd_stop(otaHttpServer); otaHttpServer = nullptr; }
}
inline bool otaPortalShouldExit() {
  int phase = otaPhase.load();
  if (phase == OTA_REBOOT) return uint32_t(millis() - otaRebootStarted.load()) >= 2000;
  uint32_t activity = otaLastActivity.load();
  if (phase != OTA_IDLE || uint32_t(millis() - activity) < OTA_PORTAL_IDLE_MS) return false;
  // Atomic exclusion: an upload and idle shutdown cannot both win.
  if (!otaPhase.compare_exchange_strong(phase, OTA_CLOSING)) return false;
  if (activity != otaLastActivity.load()) { otaPhase.store(OTA_IDLE); return false; }
  return true;
}
inline void otaResetWatchdogIfRegistered() {
  if (esp_task_wdt_status(nullptr) == ESP_OK) esp_task_wdt_reset();
}
#endif
