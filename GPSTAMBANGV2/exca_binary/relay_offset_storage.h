#ifndef GPS_RELAY_OFFSET_STORAGE_H
#define GPS_RELAY_OFFSET_STORAGE_H
#include "sd_safe_storage.h"

const char *RELAY_OFFSET_NEXT = "/dt_offset.txt.next";
const char *RELAY_OFFSET_BACKUP = "/dt_offset.txt.bak";

// Migrate a checkpoint left by the earlier relay-only implementation.
bool recoverRelayOffset() {
  const char *legacy = "/dt_offset.bak";
  if (SD.exists(legacy)) {
    uint32_t value;
    bool ok = SD.exists(DT_OFFSET_FILE) ?
        (storageReadCheckpoint(DT_OFFSET_FILE, value) && SD.remove(legacy)) :
        (storageReadCheckpoint(legacy, value) && SD.rename(legacy, DT_OFFSET_FILE));
    if (!ok) return false;
  }
  return storageRecoverUint(DT_OFFSET_FILE);
}

bool writeRelayOffset(uint32_t value) {
  return recoverRelayOffset() && storageWriteUint(DT_OFFSET_FILE, value);
}
#endif
