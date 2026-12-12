#ifndef GPS_NETWORK_WIFI_H
#define GPS_NETWORK_WIFI_H

bool isInternetWifi() {
  if (WiFi.status() != WL_CONNECTED) return false;
  String ssid = WiFi.SSID();
  for (int i = 0; i < wifiCount; ++i)
    if (ssid == wifiList[i].ssid) return true;
  return false;
}

void clearMqttTransport() {
  mqtt.disconnect();
  espClient.stop();
  ackReceived = false;
  lastAckMsgId = "";
}

void disconnectStation() {
  clearMqttTransport();
  // Keep AP mode and stored credentials. Switching is controlled by this task.
  if (!WiFi.disconnect(false, false)) logMsg("⚠️ STA disconnect request failed");
}

int cooperativeWifiScan(uint32_t timeoutMs) {
  WiFi.scanDelete();
  int state = WiFi.scanNetworks(true);
  uint32_t start = millis();
  while (state == WIFI_SCAN_RUNNING && networkRemaining(millis(), start, timeoutMs)) {
    esp_task_wdt_reset();
    serviceNetworkWait();
    delay(5);
    state = WiFi.scanComplete();
  }
  if (state == WIFI_SCAN_RUNNING) {
    esp_wifi_scan_stop();
    WiFi.scanDelete();
    return WIFI_SCAN_FAILED;
  }
  return state;
}

bool skipWifiCacheOnce = false;

bool connectKnownInternet() {
  if (isInternetWifi()) return true;
  NetworkSwitchGuard switching(networkSwitching);
  disconnectStation();
  WiFi.setSleep(false);

  bool bypassCache = skipWifiCacheOnce;
  skipWifiCacheOnce = false;

  WifiCache cache;
  if (!bypassCache && loadWifiCache(cache)) {
    WiFi.begin(wifiList[cache.index].ssid, wifiList[cache.index].pass,
               cache.channel, cache.bssid);
    uint32_t start = millis();
    while (networkRemaining(millis(), start, NETWORK_FAST_CONNECT_MS)) {
      if (isInternetWifi()) {
        if (WiFi.RSSI() >= NETWORK_STICKY_RSSI_THRESHOLD) return true;
        break; // Cached AP terlalu lemah; putus dan langsung fallback ke scan
      }
      esp_task_wdt_reset(); serviceNetworkWait(); delay(10);
    }
    disconnectStation();
  }

  int n = cooperativeWifiScan(4000);
  if (n <= 0) { WiFi.scanDelete(); return false; }
  int best = -1, scanIndex = -1, strongest = NETWORK_MIN_GATEWAY_RSSI - 1;
  for (int j = 0; j < n; ++j) {
    int rssi = WiFi.RSSI(j);
    if (rssi < NETWORK_MIN_GATEWAY_RSSI) continue;
    for (int i = 0; i < wifiCount; ++i) {
      if (WiFi.SSID(j) == wifiList[i].ssid && rssi > strongest) {
        best = i; scanIndex = j; strongest = rssi;
      }
    }
  }
  if (best < 0) { WiFi.scanDelete(); return false; }
  int channel = WiFi.channel(scanIndex);
  uint8_t bssid[6];
  bool hasBssid = WiFi.BSSID(scanIndex) != nullptr;
  if (hasBssid) memcpy(bssid, WiFi.BSSID(scanIndex), sizeof(bssid));
  WiFi.scanDelete();  // No pointer into scan memory is used after this call.
  if (hasBssid) WiFi.begin(wifiList[best].ssid, wifiList[best].pass, channel, bssid);
  else WiFi.begin(wifiList[best].ssid, wifiList[best].pass);
  uint32_t start = millis();
  while (networkRemaining(millis(), start, 6000)) {
    if (isInternetWifi()) {
      if (hasBssid) saveWifiCache(best, channel, bssid);
      return true;
    }
    esp_task_wdt_reset(); serviceNetworkWait(); delay(10);
  }
  disconnectStation();
  return false;
}
#endif
