#ifndef GPS_P2P_TRANSFER_CHECKS_H
#define GPS_P2P_TRANSFER_CHECKS_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>

// Local relay protocol only; MQTT telemetry remains unchanged.
enum ExcaBatchResult {
  EXCA_BATCH_FAILED, EXCA_BATCH_EMPTY, EXCA_BATCH_COMMITTED,
  EXCA_BATCH_BUSY, EXCA_BATCH_TIMEOUT, EXCA_BATCH_PROTOCOL_ERROR,
  EXCA_BATCH_STORAGE_ERROR, EXCA_BATCH_NO_AP
};

constexpr uint32_t RELAY_BATCH_RECORDS = 256;
constexpr uint32_t RELAY_BATCH_BYTES = RELAY_BATCH_RECORDS * 66;
constexpr uint32_t RELAY_SESSION_MAX_BATCHES = 4;
constexpr unsigned long RELAY_SESSION_BUDGET_MS = 5000;

// Strict decimal parsing: reject signs, overflow and trailing garbage.
inline bool parseTransferUint(const char *&text, uint32_t &value) {
  if (*text < '0' || *text > '9') return false;
  value = 0;
  while (*text >= '0' && *text <= '9') {
    uint32_t digit = *text++ - '0';
    if (value > (UINT32_MAX - digit) / 10) return false;
    value = value * 10 + digit;
  }
  return true;
}

inline bool parseBinaryTransferStart(const char *line, size_t recordSize,
                                     uint32_t &start, uint32_t &end) {
  if (strncmp(line, "START_BIN ", 10) != 0 || recordSize == 0) return false;
  const char *p = line + 10;
  return parseTransferUint(p, start) && *p++ == ' ' &&
         parseTransferUint(p, end) && *p == '\0' && end > start &&
         start % recordSize == 0 && end % recordSize == 0;
}

inline bool isExactBinaryTransferAck(const char *line, uint32_t expectedEnd) {
  if (strncmp(line, "ACK ", 4) != 0) return false;
  const char *p = line + 4;
  uint32_t end;
  return parseTransferUint(p, end) && *p == '\0' && end == expectedEnd;
}
#endif
