#ifndef GPS_SD_SAFE_STORAGE_H
#define GPS_SD_SAFE_STORAGE_H
#include "sd_truncate_adapter.h"

inline bool storageRemove(const char *path) {
  return !SD.exists(path) || SD.remove(path);
}
inline bool storageName(const char *path, const char *suffix, char *out, size_t size) {
  int n = snprintf(out, size, "%s%s", path, suffix);
  return n > 0 && (size_t)n < size;
}

#pragma pack(push, 1)
struct StorageUintCheckpoint {
  uint32_t magic;
  uint32_t value;
  uint16_t crc;
};
#pragma pack(pop)

inline bool storageReadCheckpoint(const char *path, uint32_t &value) {
  File f = SD.open(path, FILE_READ);
  if (!f || f.size() > 24) { if (f) f.close(); return false; }
  size_t expected = f.size();
  // New checkpoints detect bit flips in otherwise plausible decimal offsets.
  // Existing plain decimal files remain readable and migrate on the next write.
  if (expected == sizeof(StorageUintCheckpoint)) {
    StorageUintCheckpoint record{};
    if (f.read((uint8_t *)&record, sizeof(record)) != sizeof(record) || !f.seek(0)) {
      f.close(); return false;
    }
    if (record.magic == 0x315553A7UL) {
      f.close();
      if (record.crc != calculateCRC16((const uint8_t *)&record,
                                      offsetof(StorageUintCheckpoint, crc))) return false;
      value = record.value;
      return true;
    }
  }
  String s = f.readString();
  f.close();
  if (s.length() != expected) return false;
  s.trim();
  if (!s.length()) return false;
  uint32_t v = 0;
  for (size_t i = 0; i < s.length(); ++i) {
    if (s[i] < '0' || s[i] > '9') return false;
    uint32_t digit = s[i] - '0';
    if (v > (UINT32_MAX - digit) / 10) return false;
    v = v * 10 + digit;
  }
  value = v;
  return true;
}

inline bool storageRecoverUint(const char *path) {
  char backup[160];
  if (!storageName(path, ".bak", backup, sizeof(backup))) return false;
  if (!SD.exists(backup)) return true;
  uint32_t value;
  if (SD.exists(path)) {
    // A corrupt installed checkpoint is not permission to discard its backup.
    return storageReadCheckpoint(path, value) && SD.remove(backup);
  }
  return storageReadCheckpoint(backup, value) && SD.rename(backup, path);
}
inline bool storageReadUint(const char *path, uint32_t &value) {
  return storageRecoverUint(path) && storageReadCheckpoint(path, value);
}
inline bool storageWriteUint(const char *path, uint32_t value) {
  char next[160], backup[160];
  if (!storageName(path, ".next", next, sizeof(next)) ||
      !storageName(path, ".bak", backup, sizeof(backup)) ||
      !storageRecoverUint(path) || !storageRemove(next)) return false;
  File f = SD.open(next, FILE_WRITE);
  StorageUintCheckpoint record{};
  record.magic = 0x315553A7UL; record.value = value;
  record.crc = calculateCRC16((const uint8_t *)&record, offsetof(StorageUintCheckpoint, crc));
  bool ok = f && f.write((const uint8_t *)&record, sizeof(record)) == sizeof(record);
  if (f) { f.flush(); f.close(); }
  uint32_t check;
  if (!ok || !GPS_SD_SYNC(next) || !storageReadCheckpoint(next, check) || check != value) return false;
  if (SD.exists(path) && !SD.rename(path, backup)) return false;
  if (!SD.rename(next, path)) { storageRecoverUint(path); return false; }
  if (!storageReadCheckpoint(path, check) || check != value) return false;
  return storageRemove(backup);
}
inline bool storageEnsureUint(const char *path, uint32_t defaultValue) {
  if (!storageRecoverUint(path)) return false;
  uint32_t value;
  return SD.exists(path) ? storageReadCheckpoint(path, value) : storageWriteUint(path, defaultValue);
}

inline bool storageRepairTail(const char *path) {
  if (!SD.exists(path)) return true;
  File f = SD.open(path, FILE_READ);
  if (!f || f.size() > UINT32_MAX) { if (f) f.close(); return false; }
  uint32_t size = f.size();
  uint32_t aligned = size - size % sizeof(TelemetryPacketBinary);
  f.close();
  if (aligned != size) {
    if (!GPS_SD_TRUNCATE(path, aligned)) return false;
    logMsg("⚠️ Recovered incomplete SD tail: " + String(path) +
           " bytes=" + String(size - aligned));
  }
  f = SD.open(path, FILE_READ);
  if (!f || f.size() != aligned) { if (f) f.close(); return false; }
  TelemetryPacketBinary last;
  bool ok = aligned == 0 || (f.seek(aligned - sizeof(last)) &&
      f.read((uint8_t *)&last, sizeof(last)) == sizeof(last) && validateBinaryPacket(last));
  f.close();
  // A complete-size but corrupt record is preserved for inspection, not skipped.
  return ok;
}

inline bool storageEnsureSequence(const char *path, const char *log) {
  if (!storageRecoverUint(path)) return false;
  bool existed = SD.exists(path);
  uint32_t counter = 0;
  if (existed && !storageReadUint(path, counter)) return false;
  if (SD.exists(log)) {
    File f = SD.open(log, FILE_READ);
    if (!f || f.size() % sizeof(TelemetryPacketBinary)) { if (f) f.close(); return false; }
    if (f.size()) {
      TelemetryPacketBinary last;
      bool ok = f.seek(f.size() - sizeof(last)) &&
          f.read((uint8_t *)&last, sizeof(last)) == sizeof(last) && validateBinaryPacket(last);
      f.close();
      if (!ok) return false;
      if (counter < last.seq) counter = last.seq;
    } else f.close();
  }
  uint32_t saved;
  if (existed && storageReadUint(path, saved) && saved == counter) return true;
  return storageWriteUint(path, counter);
}

inline bool storageAppendPacket(const char *path, const TelemetryPacketBinary &pkt) {
  if (!validateBinaryPacket(pkt)) return false;
  uint32_t before = 0;
  if (SD.exists(path)) {
    File current = SD.open(path, FILE_READ);
    if (!current || current.size() > UINT32_MAX) { if (current) current.close(); return false; }
    before = current.size(); current.close();
  }
  if (before % sizeof(pkt) || before > UINT32_MAX - sizeof(pkt)) return false;
  File f = SD.open(path, FILE_APPEND);
  bool ok = f && f.write((const uint8_t *)&pkt, sizeof(pkt)) == sizeof(pkt);
  if (f) { f.flush(); f.close(); }
  ok = ok && GPS_SD_SYNC(path);
  f = SD.open(path, FILE_READ);
  TelemetryPacketBinary check;
  ok = ok && f && f.size() == before + sizeof(pkt) && f.seek(before) &&
       f.read((uint8_t *)&check, sizeof(check)) == sizeof(check) &&
       !memcmp(&check, &pkt, sizeof(pkt)) && validateBinaryPacket(check);
  if (f) f.close();
  if (!ok && SD.exists(path)) {
    // Single-threaded append: only the failed new record can follow 'before'.
    bool rolledBack = GPS_SD_TRUNCATE(path, before);
    logMsg(rolledBack ? "⚠️ SD append failed; previous queue restored" :
                        "❌ SD append rollback failed; storage must remain blocked");
  }
  return ok;
}

const char *STORAGE_COMPACT_JOURNAL = "/storage_compact.txn";
const char *STORAGE_COMPACT_NEXT = "/storage_compact.next";
#pragma pack(push, 1)
struct StorageCompaction {
  uint32_t magic;
  char log[128], temp[128], backup[128], offset[2][128];
  uint32_t targets[2];
  uint32_t count, originalSize, newSize, cut, contentHash;
  uint16_t crc;
};
#pragma pack(pop)

inline bool storageHashFile(const char *path, uint32_t size, uint32_t &hash) {
  File f = SD.open(path, FILE_READ);
  if (!f || f.size() != size) { if (f) f.close(); return false; }
  hash = 2166136261UL;
  uint8_t buffer[528];
  for (uint32_t left = size; left;) {
    esp_task_wdt_reset();
    size_t n = left < sizeof(buffer) ? left : sizeof(buffer);
    if (f.read(buffer, n) != n) { f.close(); return false; }
    for (size_t i = 0; i < n; ++i) hash = (hash ^ buffer[i]) * 16777619UL;
    left -= n;
  }
  f.close(); return true;
}

inline bool storageFinishCompaction(const StorageCompaction &j, bool freshlyVerified) {
  // With a backup present the installed log, if present, is always the new log.
  // Without a backup, temp+log means no rename has taken place yet.
  if (!SD.exists(j.backup) && SD.exists(j.temp)) {
    File old = SD.open(j.log, FILE_READ);
    bool ok = old && old.size() == j.originalSize;
    if (old) old.close();
    if (!ok || !SD.rename(j.log, j.backup)) return false;
  }
  if (!SD.exists(j.log)) {
    if (!SD.exists(j.backup) || !SD.exists(j.temp) || !SD.rename(j.temp, j.log)) return false;
  }
  uint32_t hash;
  if (!freshlyVerified && (!storageHashFile(j.log, j.newSize, hash) || hash != j.contentHash)) return false;
  for (uint32_t i = 0; i < j.count; ++i) {
    if (!storageWriteUint(j.offset[i], j.targets[i])) return false;
  }
  // Keep the backup until every target offset has been checkpointed.
  if (!storageRemove(j.backup)) return false;
  return SD.remove(STORAGE_COMPACT_JOURNAL);
}

inline bool storageRecoverCompaction() {
  if (!SD.exists(STORAGE_COMPACT_JOURNAL)) return true;
  StorageCompaction j{};
  File f = SD.open(STORAGE_COMPACT_JOURNAL, FILE_READ);
  bool ok = f && f.size() == sizeof(j) && f.read((uint8_t *)&j, sizeof(j)) == sizeof(j);
  if (f) f.close();
  if (!ok || j.magic != 0x31435347UL || j.count < 1 || j.count > 2 ||
      j.crc != calculateCRC16((const uint8_t *)&j, offsetof(StorageCompaction, crc)) ||
      j.cut > j.originalSize || j.newSize != j.originalSize - j.cut ||
      j.newSize % sizeof(TelemetryPacketBinary) || j.cut % sizeof(TelemetryPacketBinary)) return false;
  const char *paths[] = {j.log, j.temp, j.backup, j.offset[0], j.offset[1]};
  for (uint32_t i = 0; i < 3 + j.count; ++i)
    if (paths[i][0] != '/' || !memchr(paths[i], '\0', 128)) return false;
  for (uint32_t i = 0; i < j.count; ++i)
    if (j.targets[i] > j.newSize || j.targets[i] % sizeof(TelemetryPacketBinary)) return false;
  return storageFinishCompaction(j, false);
}

inline bool storageCleanupCompactionWork(const char *log, const char *temp) {
  if (SD.exists(STORAGE_COMPACT_JOURNAL)) return false;
  char backup[160];
  if (!storageName(log, ".swap", backup, sizeof(backup)) || SD.exists(backup)) return false;
  // An orphan work file is disposable only while its canonical queue exists.
  // Never delete a candidate that might be the only surviving queue.
  if (!SD.exists(temp)) return true;
  return SD.exists(log) && SD.remove(temp);
}

inline bool storageCompactQueue(const char *log, const char *temp,
                                const char *offset0, const char *offset1,
                                uint32_t cut, const uint32_t *targets,
                                void (*service)(), bool &ready) {
  if (!ready || !targets || !strcmp(log, temp) ||
      SD.exists(STORAGE_COMPACT_JOURNAL)) return false;
  StorageCompaction j{};
  j.magic = 0x31435347UL; j.count = offset1 ? 2 : 1; j.cut = cut;
  if (strlen(log) >= sizeof(j.log) || strlen(temp) >= sizeof(j.temp) ||
      strlen(offset0) >= sizeof(j.offset[0]) ||
      (offset1 && strlen(offset1) >= sizeof(j.offset[1]))) return false;
  strcpy(j.log, log); strcpy(j.temp, temp); strcpy(j.offset[0], offset0);
  if (offset1) strcpy(j.offset[1], offset1);
  if (!storageName(log, ".swap", j.backup, sizeof(j.backup)) ||
      SD.exists(j.backup) || !storageRemove(temp)) return false;
  File src = SD.open(log, FILE_READ);
  if (!src || cut > src.size() || cut % sizeof(TelemetryPacketBinary) || !src.seek(cut)) {
    if (src) src.close(); return false;
  }
  File dst = SD.open(temp, "w+");
  if (!dst) { src.close(); return false; }
  uint32_t readPos = cut, copied = 0;
  uint32_t hash = 2166136261UL;
  uint8_t buffer[528], check[528];  // Eight complete records per checked copy.
  bool ok = true;
  for (;;) {
    esp_task_wdt_reset();
    if (service) service();
    // ESP32 FS caches size on read-only handles. Reopen after GPS appends so
    // newly written records cannot disappear behind a stale size snapshot.
    src.close();
    src = SD.open(log, FILE_READ);
    if (!src || !src.seek(readPos)) { ok = false; break; }
    if (!ready || src.size() > UINT32_MAX || src.size() < readPos ||
        src.size() % sizeof(TelemetryPacketBinary)) { ok = false; break; }
    uint32_t left = src.size() - readPos;
    if (!left) break;
    size_t n = left < sizeof(buffer) ? left : sizeof(buffer);
    if (src.read(buffer, n) != n) { ok = false; break; }
    for (size_t i = 0; i < n; i += sizeof(TelemetryPacketBinary)) {
      TelemetryPacketBinary pkt;
      memcpy(&pkt, buffer + i, sizeof(pkt));
      if (!validateBinaryPacket(pkt)) { ok = false; break; }
    }
    if (!ok || dst.write(buffer, n) != n) { ok = false; break; }
    dst.flush();
    if (!dst.seek(copied) || dst.read(check, n) != n || memcmp(buffer, check, n) ||
        !dst.seek(copied + n)) { ok = false; break; }
    for (size_t i = 0; i < n; ++i) hash = (hash ^ buffer[i]) * 16777619UL;
    readPos += n; copied += n;
  }
  // No GPS callback from here until log and all offsets have committed together.
  src.close(); dst.flush(); dst.close();
  if (!ok || !ready || !GPS_SD_SYNC(temp)) { storageRemove(temp); return false; }
  j.originalSize = readPos; j.newSize = copied; j.contentHash = hash;
  for (uint32_t i = 0; i < j.count; ++i) {
    j.targets[i] = targets[i];
    if (targets[i] > copied || targets[i] % sizeof(TelemetryPacketBinary)) return false;
  }
  j.crc = calculateCRC16((const uint8_t *)&j, offsetof(StorageCompaction, crc));
  if (!storageRemove(STORAGE_COMPACT_NEXT)) return false;
  File f = SD.open(STORAGE_COMPACT_NEXT, FILE_WRITE);
  ok = f && f.write((const uint8_t *)&j, sizeof(j)) == sizeof(j);
  if (f) { f.flush(); f.close(); }
  StorageCompaction verify{};
  f = SD.open(STORAGE_COMPACT_NEXT, FILE_READ);
  ok = ok && f && f.size() == sizeof(verify) &&
       f.read((uint8_t *)&verify, sizeof(verify)) == sizeof(verify) && !memcmp(&verify, &j, sizeof(j));
  if (f) f.close();
  if (!ok || !GPS_SD_SYNC(STORAGE_COMPACT_NEXT) ||
      !SD.rename(STORAGE_COMPACT_NEXT, STORAGE_COMPACT_JOURNAL)) return false;
  return storageFinishCompaction(j, true);
}
#endif
