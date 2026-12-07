#ifndef GPS_COOPERATIVE_MQTT_CLIENT_H
#define GPS_COOPERATIVE_MQTT_CLIENT_H
// NetworkClient's normal write can retry for many seconds without servicing GPS.
// Bound each MQTT write; a partial packet closes the transport before any retry.
class CooperativeMqttClient : public WiFiClient {
  void (*service)() = nullptr;
public:
  void setService(void (*callback)()) { service = callback; }
  size_t write(const uint8_t *data, size_t count) override {
    size_t sent = writeNetworkBytes(*this, data, count, NETWORK_TCP_CONNECT_MS, service);
    if (sent != count) WiFiClient::stop();
    return sent;
  }
  size_t write(uint8_t data) override { return write(&data, 1); }
};
#endif
