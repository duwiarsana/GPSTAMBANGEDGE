// Last Edited: 2026-12-07
// Changelog (2026-12-07):
// - Timeout fast-connect NVS BSSID diset 1200ms (roaming cepat antar 3x NanoStation M2).
// - Ambang minimum RSSI fallback scan dilonggarkan ke -86 dBm (optimal area LOS tambang).
// - Ambang sticky-client disconnect saat gagal upload diset -85 dBm.
#ifndef GPS_NETWORK_POLICY_H
#define GPS_NETWORK_POLICY_H
#include <stdint.h>
#include "p2p_transfer_checks.h"

constexpr uint32_t NETWORK_DRAIN_INTERVAL_MS = 5;
constexpr uint32_t NETWORK_IDLE_INTERVAL_MS = 10000;
constexpr uint32_t NETWORK_TCP_CONNECT_MS = 1500;
constexpr uint32_t NETWORK_FAST_CONNECT_MS = 1200;
constexpr int NETWORK_MIN_GATEWAY_RSSI = -86;
constexpr int NETWORK_STICKY_RSSI_THRESHOLD = -85;
constexpr uint32_t NETWORK_UPLOAD_RECORDS = 16;

inline uint32_t networkRemaining(uint32_t now, uint32_t start, uint32_t limit) {
  uint32_t elapsed = now - start;
  return elapsed >= limit ? 0 : limit - elapsed;
}
struct NetworkRetry {
  uint32_t finished = 0, wait, base, maximum;
  uint8_t failures = 0;
  NetworkRetry(uint32_t initial = 10000, uint32_t cap = 60000)
      : wait(initial), base(initial), maximum(cap) {}
  bool due(uint32_t now) const { return uint32_t(now - finished) >= wait; }
  void success(uint32_t now, uint32_t delayMs) {
    finished = now; wait = delayMs; failures = 0;
  }
  void fail(uint32_t now, uint32_t jitter) {
    uint32_t delayMs = base;
    for (uint8_t i = 0; i < failures && delayMs < maximum; ++i)
      delayMs = delayMs > maximum / 2 ? maximum : delayMs * 2;
    if (failures < 10) ++failures;
    if (delayMs > maximum) delayMs = maximum;
    if (jitter > maximum - delayMs) jitter = maximum - delayMs;
    finished = now; wait = delayMs + jitter;
  }
  void requestNow(uint32_t now) { finished = now; wait = 0; }
};
struct NetworkSwitchGuard {
  bool &flag; bool previous;
  explicit NetworkSwitchGuard(bool &value) : flag(value), previous(value) { flag = true; }
  ~NetworkSwitchGuard() { flag = previous; }
};
inline bool relayResultOk(ExcaBatchResult r) {
  return r == EXCA_BATCH_EMPTY || r == EXCA_BATCH_COMMITTED || r == EXCA_BATCH_NO_AP;
}
inline const char *relayResultName(ExcaBatchResult r) {
  switch (r) {
    case EXCA_BATCH_EMPTY: return "NO_DATA";
    case EXCA_BATCH_NO_AP: return "NO_EXCA_AP";
    case EXCA_BATCH_COMMITTED: return "COMMITTED";
    case EXCA_BATCH_BUSY: return "BUSY";
    case EXCA_BATCH_TIMEOUT: return "TIMEOUT_OR_LINK_LOST";
    case EXCA_BATCH_PROTOCOL_ERROR: return "PROTOCOL_ERROR";
    case EXCA_BATCH_STORAGE_ERROR: return "STORAGE_ERROR";
    default: return "CONNECT_FAILED";
  }
}
#endif
