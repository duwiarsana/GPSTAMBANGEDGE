#ifndef GPS_SD_TRUNCATE_ADAPTER_H
#define GPS_SD_TRUNCATE_ADAPTER_H
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>
#ifndef GPS_SD_MOUNTPOINT
#define GPS_SD_MOUNTPOINT "/sd"
#endif
// SD.begin uses /sd. Check every POSIX result; never claim rollback succeeded
// merely because a file could be opened.
inline bool storageTruncateFile(const char *path, uint32_t size) {
  char full[192];
  int n = snprintf(full, sizeof(full), "%s%s", GPS_SD_MOUNTPOINT, path);
  if (n <= 0 || (size_t)n >= sizeof(full)) return false;
  off_t length = (off_t)size;
  if (length < 0 || (uint64_t)length != size) return false;
  FILE *f = fopen(full, "r+");
  if (!f) return false;
  struct stat st{};
  bool ok = fflush(f) == 0 && ftruncate(fileno(f), length) == 0 &&
            fsync(fileno(f)) == 0 && fstat(fileno(f), &st) == 0 &&
            st.st_size == length;
  if (fclose(f) != 0) ok = false;
  return ok;
}
inline bool storageSyncFile(const char *path) {
  char full[192];
  int n = snprintf(full, sizeof(full), "%s%s", GPS_SD_MOUNTPOINT, path);
  if (n <= 0 || (size_t)n >= sizeof(full)) return false;
  FILE *f = fopen(full, "r+");
  if (!f) return false;
  bool ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
  if (fclose(f) != 0) ok = false;
  return ok;
}
#ifndef GPS_SD_SYNC
#define GPS_SD_SYNC storageSyncFile
#endif

#ifndef GPS_SD_TRUNCATE
#define GPS_SD_TRUNCATE storageTruncateFile
#endif
#endif
