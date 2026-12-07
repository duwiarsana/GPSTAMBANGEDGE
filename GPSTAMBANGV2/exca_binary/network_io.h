#ifndef GPS_NETWORK_IO_H
#define GPS_NETWORK_IO_H
#include "network_policy.h"

#include <sys/socket.h>
#include <errno.h>
#include <fcntl.h>
inline int networkSendNonblocking(int fd, const uint8_t *data, size_t count) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0 || (!(flags & O_NONBLOCK) && fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)) return -1;
  int n = send(fd, data, count, MSG_DONTWAIT);
  if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
  return n;
}
#ifndef GPS_NETWORK_TRY_SEND
#define GPS_NETWORK_TRY_SEND(client, data, count) networkSendNonblocking((client).fd(), data, count)
#endif

template <class Client>
size_t writeNetworkBytes(Client &client, const uint8_t *data, size_t count,
                         uint32_t timeoutMs, void (*service)()) {
  uint32_t start = millis();
  size_t sent = 0;
  while (sent < count && client.connected() && networkRemaining(millis(), start, timeoutMs)) {
    esp_task_wdt_reset();
    if (service) service();
    if (!client.connected() || !networkRemaining(millis(), start, timeoutMs)) break;
    int n = GPS_NETWORK_TRY_SEND(client, data + sent, count - sent);
    if (n < 0 || (size_t)n > count - sent) break;
    if (n > 0) sent += n;
    else delay(1);
  }
  return sent;
}

// A timeout covers the whole line, including a slow/trickling sender.
// A partial line, embedded NUL or oversized frame is never accepted.
template <class Client>
bool readNetworkLine(Client &client, String &out, uint32_t timeoutMs,
                     void (*service)()) {
  out = "";
  uint32_t start = millis();
  while (networkRemaining(millis(), start, timeoutMs)) {
    esp_task_wdt_reset();
    if (service) service();
    while (client.available()) {
      if (!networkRemaining(millis(), start, timeoutMs)) { out = ""; return false; }
      uint8_t c;
      if (client.read(&c, 1) != 1) break;
      if (c == '\n') { out.trim(); return true; }
      if (!c || out.length() >= 96) { out = ""; return false; }
      out += (char)c;
    }
    if (!client.connected() && !client.available()) { out = ""; return false; }
    delay(1);
  }
  out = "";
  return false;
}
#endif
