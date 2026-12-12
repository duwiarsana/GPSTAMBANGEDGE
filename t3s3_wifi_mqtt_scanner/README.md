# LilyGO T3-S3 — Wi-Fi Channel Scanner & MQTT Binary ACK Tester

Alat survei lapangan berbasis **LilyGO T3-S3 (ESP32-S3 + OLED 0.96" SSD1306)** untuk:
1. **Memindai Wi-Fi 2.4 GHz lengkap dengan Channel, RSSI, dan BSSID** (memudahkan pengecekan cakupan 3x NanoStation M2 `WIFI_GATEWAY_MINING_11` di Channel 1, 6, 11 serta hotspot `EXCA*_DATA`).
2. **Tes End-to-End MQTT Binary ACK**: otomatis konek ke AP Gateway terkuat (`>= -86 dBm`), kirim 1 paket `TelemetryPacketBinary` (66 byte, `src="T3TEST"`), dan ukur **RTT ACK (ms)** dari broker `34.101.180.48:1883`.
3. **Daya Pancar Maksimum**: memanggil `WiFi.setTxPower(WIFI_POWER_19_5dBm)` di `setup()` agar hasil uji uplink selaras dengan firmware DT & EXCA `GPSTAMBANGV2`.

## Pinout LilyGO T3-S3 (Default)
- **OLED SSD1306 (128x64 I2C)**: `SDA = GPIO 18`, `SCL = GPIO 17`, alamat `0x3C`
- **Tombol BOOT**: `GPIO 0`
- **LED Onboard**: `GPIO 37`

## Cara Menggunakan di Lapangan
- **Tekan singkat tombol BOOT (`< 1 detik`)**: Ganti halaman OLED:
  - **Page 1 (Scanner)**: Menampilkan jumlah AP, jumlah Gateway (`*`), jumlah EXCA (`E`), serta 5 AP terkuat (`CH`, `RSSI`, `SSID`).
  - **Page 2 (MQTT ACK)**: Menampilkan Channel & BSSID AP yang terhubung, RSSI, waktu konek Wi-Fi (ms), status ACK, RTT (ms), dan rasio `OK / Total`.
- **Tahan tombol BOOT (`>= 1.5 detik`)**: Paksa jalankan scan + tes MQTT ACK saat itu juga.
- **Serial Monitor (`115200 baud`)**: Menampilkan tabel lengkap seluruh AP (No, CH, RSSI, BSSID penuh, Auth, Tag `GW`/`EXCA`, SSID) dan log detail tes ACK.

## Kompilasi (Arduino IDE / `arduino-cli`)
- **Board**: `ESP32S3 Dev Module` (`esp32:esp32:esp32s3`)
- **USB CDC On Boot**: `Enabled` (agar Serial Monitor muncul lewat port USB-C T3-S3)
- **Library yang dibutuhkan**: `Adafruit GFX Library`, `Adafruit SSD1306`, `PubSubClient`, `ArduinoJson`
