#ifndef GPS_OTA_IMAGE_GATE_H
#define GPS_OTA_IMAGE_GATE_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>

struct OtaIdentity { uint8_t bytes[24]; };
constexpr uint8_t otaIdentityMagic[16] = {'G','P','S','T','A','M','B','A','N','G','V','2','O','T','A','!'};
constexpr OtaIdentity makeOtaIdentity(uint8_t role) {
  OtaIdentity out{};
  for (size_t i = 0; i < 16; ++i) out.bytes[i] = otaIdentityMagic[i];
  out.bytes[16] = 1; out.bytes[17] = role;
  uint32_t hash = 2166136261UL;
  for (size_t i = 0; i < 20; ++i) hash = (hash ^ out.bytes[i]) * 16777619UL;
  for (size_t i = 0; i < 4; ++i) out.bytes[20+i] = (uint8_t)(hash >> (8*i));
  return out;
}
inline uint32_t otaRead32(const uint8_t *p) {
  return uint32_t(p[0]) | (uint32_t(p[1])<<8) | (uint32_t(p[2])<<16) | (uint32_t(p[3])<<24);
}
enum class OtaImageError { None, Size, Header, Chip, Layout, Checksum, Identity };

// Parses the exact ESP32 application layout while streaming. No full-image RAM
// buffer is needed. SHA-256 is checked separately with the SDK before Update.end.
class OtaImageGate {
  uint32_t expected, position = 0, dataLeft = 0, paddedEnd = 0;
  uint8_t role, header[24]{}, segmentHeader[8]{}, segmentBytes = 0, segments = 0;
  uint8_t checksum = 0xef, window[24]{}, windowNext = 0, identities = 0;
  uint32_t windowSeen = 0, descriptor = 0;
  OtaImageError failure = OtaImageError::None;
  bool setError(OtaImageError e) { failure = e; return false; }
  bool finishSegments() {
    if (position > UINT32_MAX - 48) return setError(OtaImageError::Layout);
    paddedEnd = (position + 1 + 15) & ~uint32_t(15);
    return paddedEnd + 32 == expected || setError(OtaImageError::Layout);
  }
  bool scanIdentity(uint8_t c) {
    window[windowNext] = c; windowNext = (windowNext + 1) % 24; ++windowSeen;
    if (windowSeen < 24 || window[windowNext] != otaIdentityMagic[0]) return true;
    uint8_t record[24];
    for (size_t i = 0; i < 24; ++i) record[i] = window[(windowNext + i) % 24];
    if (memcmp(record, otaIdentityMagic, 16) || record[16] != 1 || record[18] || record[19]) return true;
    uint32_t hash = 2166136261UL;
    for (size_t i = 0; i < 20; ++i) hash = (hash ^ record[i]) * 16777619UL;
    if (hash != otaRead32(record + 20)) return true;
    if (record[17] != role || ++identities != 1) return setError(OtaImageError::Identity);
    return true;
  }
public:
  uint8_t imageDigest[32]{};
  OtaImageGate(uint8_t deviceRole, uint32_t size) : expected(size), role(deviceRole) {
    if (size < 512 || (role != 1 && role != 2)) failure = OtaImageError::Size;
  }
  OtaImageError error() const { return failure; }
  uint32_t received() const { return position; }
  bool feed(const uint8_t *bytes, size_t count) {
    if (failure != OtaImageError::None || count > expected - position) return setError(OtaImageError::Size);
    for (size_t i = 0; i < count; ++i) {
      uint8_t c = bytes[i]; uint32_t at = position++;
      if (!scanIdentity(c)) return false;
      if (at < 24) {
        header[at] = c;
        if (at == 23) {
          if (header[0] != 0xe9 || !header[1] || header[1] > 16 || header[23] != 1)
            return setError(OtaImageError::Header);
          if (header[12] || header[13]) return setError(OtaImageError::Chip);
          segments = header[1];
        }
      } else if (segments) {
        if (dataLeft) {
          checksum ^= c; --dataLeft;
          if (at >= 32 && at < 36) descriptor |= uint32_t(c) << (8 * (at - 32));
          if (!dataLeft && --segments == 0 && !finishSegments()) return false;
        } else {
          segmentHeader[segmentBytes++] = c;
          if (segmentBytes == 8) {
            dataLeft = otaRead32(segmentHeader + 4); segmentBytes = 0;
            if (dataLeft > expected - position || (position == 32 && dataLeft < 256))
              return setError(OtaImageError::Layout);
            if (!dataLeft && --segments == 0 && !finishSegments()) return false;
          }
        }
      } else {
        if (!paddedEnd) return setError(OtaImageError::Layout);
        if (at < paddedEnd - 1 && c != 0) return setError(OtaImageError::Layout);
        if (at == paddedEnd - 1 && c != checksum) return setError(OtaImageError::Checksum);
        if (at >= paddedEnd) imageDigest[at - paddedEnd] = c;
      }
    }
    return true;
  }
  bool finish() {
    if (failure != OtaImageError::None) return false;
    if (position != expected || segments || !paddedEnd) return setError(OtaImageError::Size);
    if (descriptor != 0xabcd5432UL) return setError(OtaImageError::Header);
    if (identities != 1) return setError(OtaImageError::Identity);
    return true;
  }
};
#endif
