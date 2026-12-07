#ifndef GPS_RELAY_TRANSFER_STORAGE_H
#define GPS_RELAY_TRANSFER_STORAGE_H
#include "sd_truncate_adapter.h"

// Immutable batch files avoid rewriting the existing relay backlog.
// A durable journal keeps incomplete work invisible to the MQTT publisher.
const char *RELAY_RECEIVE_FILE = "/relay_temp.bin";
const char *RELAY_BATCH_DIR = "/relay_batches";
const char *RELAY_SEEN_DIR = "/relay_seen";
const char *RELAY_JOURNAL_FILE = "/relay_pending.bin";
const char *RELAY_JOURNAL_TEMP = "/relay_pending.tmp";
const char *RELAY_BATCH_WORK = "/relay_batch_work.bin";
const char *RELAY_SEEN_WORK = "/relay_seen_work.bin";

#pragma pack(push, 1)
struct RelayJournal {
  uint32_t magic;
  uint32_t receivedSize;
  uint32_t skipBytes;
  uint32_t contentHash;
  uint16_t crc;
};
#pragma pack(pop)

bool relayRemoveIfExists(const char *path) {
  return !SD.exists(path) || SD.remove(path);
}

bool validateRelayFile(const char *path, uint32_t expectedSize) {
  if (!expectedSize || expectedSize > RELAY_BATCH_BYTES ||
      expectedSize % sizeof(TelemetryPacketBinary)) return false;
  File f = SD.open(path, FILE_READ);
  if (!f || f.size() != expectedSize) {
    if (f) f.close();
    return false;
  }
  TelemetryPacketBinary first{}, pkt;
  for (uint32_t offset = 0; offset < expectedSize; offset += sizeof(pkt)) {
    esp_task_wdt_reset();
    handleDTGps();
    if (f.read((uint8_t *)&pkt, sizeof(pkt)) != sizeof(pkt) ||
        !validateBinaryPacket(pkt)) {
      f.close();
      return false;
    }
    if (offset == 0) first = pkt;
    if (memcmp(first.src, pkt.src, sizeof(pkt.src)) || first.imei != pkt.imei) {
      f.close();
      return false;
    }
  }
  f.close();
  return true;
}

bool copyRelayBytes(File &src, File &dst, uint32_t count) {
  uint8_t buffer[1024];
  while (count) {
    esp_task_wdt_reset();
    handleDTGps();
    size_t n = count < sizeof(buffer) ? count : sizeof(buffer);
    if (src.read(buffer, n) != n || dst.write(buffer, n) != n) return false;
    count -= n;
  }
  return true;
}

bool relayContentHash(uint32_t expectedSize, uint32_t &hash) {
  File f = SD.open(RELAY_RECEIVE_FILE, FILE_READ);
  if (!f || f.size() != expectedSize) { if (f) f.close(); return false; }
  hash = 2166136261UL;
  uint8_t buffer[1024];
  for (uint32_t left = expectedSize; left;) {
    esp_task_wdt_reset();
    handleDTGps();
    size_t n = left < sizeof(buffer) ? left : sizeof(buffer);
    if (f.read(buffer, n) != n) { f.close(); return false; }
    for (size_t i = 0; i < n; ++i) hash = (hash ^ buffer[i]) * 16777619UL;
    left -= n;
  }
  f.close();
  return true;
}

// Hex source + IMEI avoids filename injection and keeps different units separate.
bool relayPaths(uint32_t receivedSize, uint32_t skipBytes,
                char *receipt, size_t receiptSize, char *batch, size_t batchSize) {
  File f = SD.open(RELAY_RECEIVE_FILE, FILE_READ);
  TelemetryPacketBinary first, last;
  bool ok = f && f.seek(skipBytes) &&
            f.read((uint8_t *)&first, sizeof(first)) == sizeof(first) &&
            f.seek(receivedSize - sizeof(last)) &&
            f.read((uint8_t *)&last, sizeof(last)) == sizeof(last);
  if (f) f.close();
  if (!ok) return false;
  char srcHex[17];
  for (size_t i = 0; i < 8; ++i)
    snprintf(srcHex + i * 2, 3, "%02x", (unsigned char)first.src[i]);
  int r = snprintf(receipt, receiptSize, "%s/%s_%016llx.bin", RELAY_SEEN_DIR,
                   srcHex, (unsigned long long)first.imei);
  int b = snprintf(batch, batchSize, "%s/%s_%016llx_%08x_%08x_%08x_%08x.bin",
                   RELAY_BATCH_DIR, srcHex, (unsigned long long)first.imei,
                   first.timestamp, first.seq, last.timestamp, last.seq);
  return r > 0 && (size_t)r < receiptSize && b > 0 && (size_t)b < batchSize;
}

bool recoverRelayReceipt(const char *receipt) {
  char backup[128];
  snprintf(backup, sizeof(backup), "%s.bak", receipt);
  if (!SD.exists(backup)) return true;
  return SD.exists(receipt) ? SD.remove(backup) : SD.rename(backup, receipt);
}

// Only the latest batch for each EXCA is needed for an ACK-loss retry.
// Compare bytes, not file offsets: EXCA compaction can change its offsets.
bool relayOverlap(const char *receipt, uint32_t receivedSize, uint32_t &skipBytes) {
  skipBytes = 0;
  if (!recoverRelayReceipt(receipt)) return false;
  if (!SD.exists(receipt)) return true;
  File old = SD.open(receipt, FILE_READ);
  uint32_t oldSize = old ? old.size() : 0;
  if (old) old.close();
  if (!validateRelayFile(receipt, oldSize)) return false;
  old = SD.open(receipt, FILE_READ);
  File incoming = SD.open(RELAY_RECEIVE_FILE, FILE_READ);
  if (!old || !incoming) { if (old) old.close(); if (incoming) incoming.close(); return false; }
  TelemetryPacketBinary a, b;
  // Longest suffix of the previous batch equal to this incoming prefix.
  for (uint32_t pos = 0; pos < oldSize; pos += sizeof(a)) {
    uint32_t overlap = oldSize - pos;
    if (overlap > receivedSize) continue;
    if (!old.seek(pos) || !incoming.seek(0)) { old.close(); incoming.close(); return false; }
    bool same = true;
    for (uint32_t n = 0; n < overlap; n += sizeof(a)) {
      esp_task_wdt_reset();
      handleDTGps();
      if (old.read((uint8_t *)&a, sizeof(a)) != sizeof(a) ||
          incoming.read((uint8_t *)&b, sizeof(b)) != sizeof(b)) {
        old.close(); incoming.close(); return false;
      }
      if (memcmp(&a, &b, sizeof(a))) { same = false; break; }
    }
    if (same) { skipBytes = overlap; break; }
  }
  old.close(); incoming.close();
  return true;
}

bool relayWriteSlice(const char *work, uint32_t start, uint32_t length) {
  if (!relayRemoveIfExists(work)) return false;
  File src = SD.open(RELAY_RECEIVE_FILE, FILE_READ);
  File dst = SD.open(work, FILE_WRITE);
  bool ok = src && dst && src.seek(start) && copyRelayBytes(src, dst, length);
  if (src) src.close();
  if (dst) { dst.flush(); dst.close(); }
  return ok && GPS_SD_SYNC(work) && validateRelayFile(work, length);
}

bool relaySliceMatches(const char *path, uint32_t start, uint32_t length) {
  File src = SD.open(RELAY_RECEIVE_FILE, FILE_READ);
  File dst = SD.open(path, FILE_READ);
  bool ok = src && dst && dst.size() == length && src.seek(start);
  uint8_t a[512], b[512];
  while (ok && length) {
    esp_task_wdt_reset(); handleDTGps();
    size_t n = length < sizeof(a) ? length : sizeof(a);
    ok = src.read(a, n) == n && dst.read(b, n) == n && !memcmp(a, b, n);
    length -= n;
  }
  if (src) src.close();
  if (dst) dst.close();
  return ok;
}

bool completeRelayJournal(const RelayJournal &j) {
  uint32_t hash;
  if (!validateRelayFile(RELAY_RECEIVE_FILE, j.receivedSize) ||
      !relayContentHash(j.receivedSize, hash) || hash != j.contentHash) return false;
  char receipt[112], batch[128], backup[128];
  if (!relayPaths(j.receivedSize, j.skipBytes, receipt, sizeof(receipt), batch, sizeof(batch))) return false;
  uint32_t length = j.receivedSize - j.skipBytes;
  if (SD.exists(batch)) {
    if (!relaySliceMatches(batch, j.skipBytes, length)) return false;
  } else {
    if (!relayWriteSlice(RELAY_BATCH_WORK, j.skipBytes, length) ||
        !SD.rename(RELAY_BATCH_WORK, batch)) return false;
  }
  // Install the retry receipt while the publisher is still blocked by journal.
  if (!recoverRelayReceipt(receipt) ||
      !relayWriteSlice(RELAY_SEEN_WORK, 0, j.receivedSize)) return false;
  snprintf(backup, sizeof(backup), "%s.bak", receipt);
  if (SD.exists(receipt) && !SD.rename(receipt, backup)) return false;
  if (!SD.rename(RELAY_SEEN_WORK, receipt)) {
    recoverRelayReceipt(receipt);
    return false;
  }
  if (!relayRemoveIfExists(backup)) return false;
  // This is the commit point: batch + receipt already verified and installed.
  if (!SD.remove(RELAY_JOURNAL_FILE)) return false;
  SD.remove(RELAY_RECEIVE_FILE);
  return true;
}

bool recoverRelayTransfer() {
  // Migration/recovery for a queue left by the previous V2 implementation.
  const char *legacyBackup = "/relay_backup.bin";
  if (SD.exists(legacyBackup)) {
    bool ok = SD.exists(RELAY_LOG_FILE_BIN) ? SD.remove(legacyBackup) :
              SD.rename(legacyBackup, RELAY_LOG_FILE_BIN);
    if (!ok) return false;
  }
  if ((!SD.exists(RELAY_BATCH_DIR) && !SD.mkdir(RELAY_BATCH_DIR)) ||
      (!SD.exists(RELAY_SEEN_DIR) && !SD.mkdir(RELAY_SEEN_DIR))) return false;
  if (!SD.exists(RELAY_JOURNAL_FILE)) return true;
  RelayJournal j{};
  File f = SD.open(RELAY_JOURNAL_FILE, FILE_READ);
  bool ok = f && f.size() == sizeof(j) && f.read((uint8_t *)&j, sizeof(j)) == sizeof(j);
  if (f) f.close();
  if (!ok || j.magic != 0x31584252UL ||
      j.crc != calculateCRC16((const uint8_t *)&j, offsetof(RelayJournal, crc)) ||
      !j.receivedSize || j.receivedSize > RELAY_BATCH_BYTES ||
      j.receivedSize % sizeof(TelemetryPacketBinary) || j.skipBytes >= j.receivedSize ||
      j.skipBytes % sizeof(TelemetryPacketBinary)) return false;
  return completeRelayJournal(j);
}

bool commitReceivedRelay(uint32_t receivedSize) {
  // Caller must recover before replacing RELAY_RECEIVE_FILE.
  if (SD.exists(RELAY_JOURNAL_FILE) || !GPS_SD_SYNC(RELAY_RECEIVE_FILE) ||
      !validateRelayFile(RELAY_RECEIVE_FILE, receivedSize)) return false;
  char receipt[112], batch[128];
  if (!relayPaths(receivedSize, 0, receipt, sizeof(receipt), batch, sizeof(batch))) return false;
  uint32_t skipBytes;
  if (!relayOverlap(receipt, receivedSize, skipBytes)) return false;
  if (skipBytes == receivedSize) {
    SD.remove(RELAY_RECEIVE_FILE);
    return true;  // ACK lost: already queued or published; do not enqueue again.
  }
  RelayJournal j{};
  j.magic = 0x31584252UL; j.receivedSize = receivedSize; j.skipBytes = skipBytes;
  if (!relayContentHash(receivedSize, j.contentHash)) return false;
  j.crc = calculateCRC16((const uint8_t *)&j, offsetof(RelayJournal, crc));
  if (!relayRemoveIfExists(RELAY_JOURNAL_TEMP)) return false;
  File f = SD.open(RELAY_JOURNAL_TEMP, FILE_WRITE);
  bool ok = f && f.write((const uint8_t *)&j, sizeof(j)) == sizeof(j);
  if (f) { f.flush(); f.close(); }
  RelayJournal check{};
  f = SD.open(RELAY_JOURNAL_TEMP, FILE_READ);
  ok = ok && f && f.size() == sizeof(check) &&
       f.read((uint8_t *)&check, sizeof(check)) == sizeof(check) && !memcmp(&j, &check, sizeof(j));
  if (f) f.close();
  if (!ok || !GPS_SD_SYNC(RELAY_JOURNAL_TEMP) ||
      !SD.rename(RELAY_JOURNAL_TEMP, RELAY_JOURNAL_FILE)) return false;
  return completeRelayJournal(j);
}
#endif
