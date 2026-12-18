# Laporan Infrastruktur Jaringan, Optimasi Lapangan & Monitoring Mining NetMon (08–09 Desember 2026)

Dokumen ini melengkapi dokumentasi firmware `GPSTAMBANGV2` dengan catatan lengkap pekerjaan sisi infrastruktur lapangan (MikroTik RB750r2, 3x Ubiquiti NanoStation M2, WireGuard VPN), sistem monitoring terpusat **Mining NetMon**, serta hasil verifikasi live armada (19 unit: 3 EXCA + 16 DT) pada Hari Ke-1 (08 Des 2026) dan Hari Ke-2 (09 Des 2026).

Seluruh pekerjaan infrastruktur dan monitoring dijalankan **tanpa mengubah struktur biner `TelemetryPacketBinary` (66 byte), topik MQTT (`kutai/fleet/binary` & `kutai/fleet/ack_binary/+`), maupun backend produksi (`34.101.180.48:1883`)**.

---

## 1. Arsitektur Jaringan & Alokasi Perangkat

Data telemetri armada tetap mengalir langsung dari MikroTik RB750r2 ke MQTT Broker produksi. Seluruh manajemen perangkat dan polling metrik melewati tunnel terenkripsi **WireGuard VPN** (menembus CGNAT tanpa mengubah layanan L2TP eksisting `l2tp-porta` & `l2tp-tani`).

| Perangkat | Alamat IP | Port / Interface | Konfigurasi Utama |
| :--- | :--- | :--- | :--- |
| **VPS Hub & NetMon** | `76.13.19.250` / `10.10.0.1/24` | `wg0` (UDP `51820`), HTTP `:8088` | Ubuntu 24.04, WireGuard Hub, `mining-netmon.service` (FastAPI + SQLite WAL 30 hari, login sesi HMAC + rate-limit) |
| **MikroTik RB750r2** | `192.168.127.2` / `10.10.0.2/24` | Port 1 WAN Modem, `wg-vps` (keepalive 25s) | RouterOS 7.16.2, `BRIDGE_LAN`, DHCP `.10–.240` (lease 3 hari), NTP Indonesia, 4 Netwatch |
| **AP 1 (Radio A)** | `192.168.127.250` | Port 3 (`ether3_RADIO_A`) | NanoStation M2 (`XW.v6.2.0`), Ch 1 (`2412 MHz`), 20 MHz, 24 dBm, arah lurus ke pit |
| **AP 2 (Radio B)** | `192.168.127.251` | Port 4 (`ether4_RADIO_B`) | NanoStation M2 (`XW.v6.2.0`), Ch 11 (`2462 MHz`), 20 MHz, 24 dBm, sektor utama pit |
| **AP 3 (NSM2)** | `192.168.127.252` | Port 2 (`ether2_LAN`) | NanoStation M2 (`XW.v6.2.0`), Ch 6 (`2437 MHz`), 20 MHz, 24 dBm, ditundukkan ke jalur hauling bawah |
| **Klien Admin VPN** | `10.10.0.10` (HP), `10.10.0.11` (Mac) | WireGuard Peer | Akses langsung ke MikroTik, 3x AP, dan dashboard |

---

## 2. Pekerjaan Infrastruktur yang Dilaksanakan

### 2.1 MikroTik hEX lite (RB750r2)
- Menambahkan WireGuard client `wg-vps` ke VPS (`persistent-keepalive=25s`), verifikasi 0% packet loss dari VPS ke router dan ketiga AP.
- Mempersempit `dhcp_pool3` menjadi `192.168.127.10-192.168.127.240` agar tidak bentrok dengan IP statis 3 AP (`.250/.251/.252`).
- Menaikkan `lease-time` DHCP dari `30m` ke `3d` agar roaming ESP32 lebih cepat tanpa re-negosiasi IP berulang.
- Memindahkan binding IP `192.168.127.2/24` dari port slave `ether5_LB` ke `BRIDGE_LAN`.
- Mengaktifkan NTP Client (`0.id.pool.ntp.org`, `1.id.pool.ntp.org`) dan 4 target Netwatch (`AP1-RadioA`, `AP2-RadioB`, `AP3-NSM2`, serta TCP probe `MQTT-Broker` port `1883`).

### 2.2 Optimasi 3x Ubiquiti NanoStation M2 (`WIFI_GATEWAY_MINING_11`, WPA2-AES)
- **airMAX dinonaktifkan** (`radio.1.polling=disabled`) di AP 2 dan AP 3 yang sebelumnya menolak klien ESP32 standar (0 paket RX/TX).
- **Country & TX Power diseragamkan:** `countrycode=840` (mengatasi limit 9 dBm pada AP 2), daya pancar seragam **`24 dBm`** di ketiga AP.
- **ACK Distance diseragamkan:** dari 24–37,5 km diturunkan ke **`1,5 km`** (Auto Adjust) agar slot retry 802.11 lebih responsif.
- **Pembagian Kanal 2.4 GHz (RF Site Survey):** AP 2 (sektor tersibuk) dipindah dari Ch 6 (interferensi `-63 dBm`) ke **Ch 11** (kanal terbersih, noise `-97 dBm`), langsung menaikkan CCQ AP 2 dari `61,1%` ke `91,7%`. Kanal final: **AP 1 = Ch 1, AP 2 = Ch 11, AP 3 = Ch 6**.
- **Client Isolation (`wireless.1.l2_isolation=enabled`)** dan **Ping Watchdog** ke `192.168.127.2` tiap 60 detik diaktifkan di ketiga AP; AP 1 di-reboot bersih setelah 59 hari uptime.
- **Penyesuaian Fisik Hari Ke-2 (09 Des ~10:20 WITA):** AP 3 (Port 2, panel tengah) ditundukkan ke jalur hauling bawah; hasil WiFi Analyzer menunjukkan sinyal Ch 6 naik dari `-90 dBm` menjadi `-76 dBm` (+14 dB) dengan ketiga kanal terpisah bersih.

### 2.3 Sistem Monitoring Terpusat: Mining NetMon
- Berjalan sebagai `mining-netmon.service` di VPS (`MemoryMax=256M`, SQLite WAL retensi 30 hari di `/opt/mining-netmon/data/netmon.db`).
- **Akses:** `http://76.13.19.250:8088` (terkunci di balik halaman `/login` dengan cookie HMAC-SHA256 `HttpOnly` + rate-limit 10x/5 mnt) atau `http://10.10.0.1:8088` via WireGuard.
- **Kolektor Pasif & Read-Only (Zero Impact ke Produksi):**
  - SSH Multiplex AP Poller tiap 5 detik (`wstalist` + `athstats` TX Retry %).
  - MikroTik REST API Poller tiap 25 detik (CPU, RAM, DHCP, Netwatch, ping WAN `8.8.8.8`, TCP Broker latency, log downtime).
  - Passive MQTT Observer real-time 1 detik (QoS 0, parse GPS timestamp pada byte offset 23 paket 66-byte untuk klasifikasi **Backlog Delay** & deduplikasi ACK).
- **Fitur Dashboard & Bot Telegram (`@KE_MONITORING_BOT`):**
  - Filter ketat **murni ESP32** (HP/laptop non-ESP32 dan board uji `T3-S3` otomatis ditandai `ADMIN` dan dikecualikan dari statistik 1j/6j/24j/7h/30h).
  - Kartu AP menampilkan jumlah **Sesi Ditangani** mengikuti rentang waktu aktif, ditambah tab **Rekap ESP32 30 Hari**, **Auto-Suggest MAC ↔ Unit ID**, ekspor CSV, alert bell popover ringkas, serta laporan shift otomatis pukul `07:00` & `19:00 WITA`.

---

## 3. Ringkasan Hasil Lapangan (Hari 1 vs Hari 2)

Data perbandingan per **08 Des 15:36 WITA** vs **09 Des 00:00–16:38 WITA** (murni ESP32):

| Indikator | Hari 1 (08 Des) | Hari 2 (09 Des, 00:00–16:38) |
| :--- | :--- | :--- |
| Total sesi Wi-Fi ESP32 | 319 sesi (76,8% sukses) | **1.186 sesi (79,8% sukses, hanya 8 loss)** |
| Record MQTT masuk / ACK | 51.551 rec / 97,5% ACK | **78.852 rec / 96,4% ACK** |
| Porsi beban AP 1 / AP 2 / AP 3 | 5,8% / 93,4% / 0,9% | **17,2% / 79,1% / 3,7%** |
| Sesi AP 3 (Ch 6) | 12 sesi (0 loss) | **135 sesi (85,9% efektif, 0 loss, Retry 11,7%)** |
| TX Retry AP 2 (Ch 11) | 33,0% | **27,6%** (6 jam terakhir 26,8%) |
| Uptime MikroTik / Broker | 100% / 100% | **100% / 99,8%** (CPU 2%, avg broker 37,8 ms) |

### Audit Lengkap 19 Unit Armada (3 EXCA + 16 DT)
- **16 dari 16 unit operasional (100%) terdeteksi & ter-mapping lengkap:**
  - **EXCA aktif (2):** `EXCA516`, `EXCA518`
  - **DT aktif & sehat (10):** `DT577`, `DT581`, `DT582`, `DT586`, `DT589`, `DT590`, `DT591`, `DT592`, `DT593`, `DT594`
  - **DT aktif tapi sinyal lemah (`-91,8` s/d `-93,0 dBm`, prioritas cek fisik antena/pigtail) (4):** `DT575`, `DT583`, `DT584`, `DT588`
- **3 unit terkonfirmasi breakdown di bengkel (wajar 0 data):** `EXCA511`, `DT585`, `DT587`.

---

## 4. Tindak Lanjut Lapangan yang Direkomendasikan

1. **Prioritas 1 — Cek Fisik Antena 3 dBi & Kabel Pigtail pada 4 DT Kritis (`DT575`, `DT583`, `DT584`, `DT588`):** Periksa konektor IPEX/SMA (longgar/korosi), kabel RG174 terjepit pintu kabin, atau antena patah. Keempat unit ini berada 3–6 dB lebih lemah dibanding armada lain yang memakai antena serupa.
2. **Prioritas 2 — Evaluasi Arah AP 3 selama 1 Shift Penuh:** Pantau kartu *Sesi Ditangani* di dashboard; bila porsi AP 3 masih di bawah 10%, pertimbangkan sedikit penyesuaian elevasi untuk jangkauan hauling lebih jauh.
3. **Prioritas 3 — Perawatan Ringan Instalasi Tiang:** Ganti cable ties putih dengan klem stainless atau cable ties hitam UV-resistant, serta bungkus sambungan konektor/coupler UTP di bawah unit terbawah dengan *rubber tape* anti-air.
4. **Prioritas 4 — Pantau `DT577` & `DT594`:** Pastikan status operasional `DT594` dan cek antrean MQTT/antena `DT577`.

---

## 5. Pembaruan Lanjutan (12–19 Desember 2026)

- **Uji Koneksi Serentak / Concurrent Test (12 Des 2026, koordinasi Pak Sufyan / KE):**
  - **LULUS 100% (0 loss):** Seluruh **14 unit operasional (2 EXCA + 12 DT)** yang masuk arena pit terkoneksi bersamaan dengan efektivitas **93,1%** pada jam uji (`54` ok, `4` lemah, `0` loss), CPU MikroTik `0%`, dan `0` downtime.
  - Akumulasi 24 jam mencapai **140.800 record MQTT (`96,9%` ACK)** dan **1.829 sesi Wi-Fi (`69,25 MB`, `0` loss)** dengan pembagian beban 3 AP semakin merata: **AP 2 `64,7%` | AP 1 `19,8%` | AP 3 `15,5%`** (557 sesi, 0 loss).
- **Peta Lokasi Live Armada (Real-Time MQTT) di Tab Ringkasan:**
  - Ditambahkan tabel SQLite `unit_positions` dan endpoint `/api/map/positions` yang mem-parsing koordinat `lat/lon`, kecepatan, arah, elevasi, tegangan aki, status mesin (`ignition`), dan `PTO` langsung dari paket biner 66-byte MQTT.
  - Tampil langsung di halaman utama **Ringkasan** Mining NetMon menggunakan Leaflet (citra satelit Esri default + opsi OpenStreetMap, jejak lintasan 25 titik, update 3 detik, dan proteksi anti-loncat mundur saat unit menguras backlog lama).
- **Koreksi Pemetaan MAC `DT577` ↔ `DT582` (12 Des 2026):**
  - Cross-check 4 hari membuktikan **`DT582` = `28:05:A5:35:17:2C`** (`esp32-35172C`, 1.368/1.368 mnt cocok, sinyal sehat `-88,6 dBm`) dan **`DT577` = `28:05:A5:34:FA:10`** (`esp32-34FA10`, 11/11 mnt cocok, sinyal lemah `-92,7 dBm`). Mapping di database sudah diperbaiki.
- **Verifikasi Batching 16-Record & Relay `EXCA511` (17 Des 2026):**
  - Terverifikasi seluruh unit backlog (`DT577`, `DT584`, `DT588`, `DT575`, `DT583`, `EXCA511`) mengirim penuh **14,5–16,0 record per paket MQTT (~1 KB/publish)** dengan ACK normal (`89–97%`). Kelambatan menyusul real-time pada `DT577`/`DT584`/`DT588` murni akibat sinyal lemah (`-92,5` s/d `-92,7 dBm`) + besarnya tumpukan backlog sejak September 2026.
  - Terbukti `EXCA511` sempat masuk 1x via relay DT pada `10/12 15:49` (48 rec, 100% ACK, data 05/10).
- **Auto-Recovery WireGuard di MikroTik RB750r2 (19 Des 2026):**
  - Setelah insiden putus tunnel WireGuard akibat pergantian sesi NAT/CGNAT ISP lokasi (`18/12 04:40 WITA`, sementara MQTT produksi tetap mengalir normal), dipasang scheduler **`wg-vps-watchdog`** di MikroTik (`interval=2m`, `start-time=startup`):
    - Ping `10.10.0.1` 3x setiap 2 menit.
    - Jika gagal 3x berturut-turut: log warning → disable `wg-vps` → hapus entry conntrack UDP lama ke `76.13.19.250:51820` → delay 3 detik → enable kembali `wg-vps`.

---

## 6. Runbook Troubleshooting Cepat (Referensi Sesi Baru)

Gunakan panduan ini untuk diagnosa cepat jika ada gangguan di kemudian hari. *(Seluruh kredensial tersimpan aman hanya di `/opt/mining-netmon/.env` dengan izin `600` pada VPS `76.13.19.250`, tidak dicatat di repositori).*

1. **Jika MikroTik tampak OFFLINE di dashboard:**
   - Cek di VPS: `wg show` (lihat `latest handshake` peer `10.10.0.2`), `ping -c 2 10.10.0.2`, dan cek timestamp terakhir data MQTT di `/opt/mining-netmon/data/netmon.db` (`SELECT MAX(last_ts) FROM mqtt_minute`).
   - **Jika MQTT masih masuk real-time tapi WireGuard putus:** internet & MikroTik lokasi hidup normal, hanya tunnel `wg-vps` yang tersangkut CGNAT (tunggu scheduler `wg-vps-watchdog` mereset tiap 2 menit; jika tetap belum pulih, lakukan toggle `wg-vps` atau reboot modem/MikroTik di lokasi).
   - **Jika WireGuard putus DAN MQTT berhenti total:** cek listrik atau koneksi internet/modem di lokasi tambang.
2. **Cek Layanan Monitoring di VPS (`root@76.13.19.250`):**
   - Status service: `systemctl status mining-netmon.service wg-quick@wg0`
   - Log error terbaru: `journalctl -u mining-netmon -n 50 --no-pager`
   - Direktori aplikasi: `/opt/mining-netmon/` (`app.py`, `collector.py`, `db.py`, `static/index.html`, `static/login.html`, `data/netmon.db`).
3. **Cek MikroTik & 3x AP via WireGuard (dari VPS):**
   - MikroTik REST API: `http://10.10.0.2/rest/system/resource` & `/rest/system/scheduler` (verifikasi `wg-vps-watchdog`).
   - Akses SSH ke 3x AP (`.250` AP1 Ch1, `.251` AP2 Ch11, `.252` AP3 Ch6): wajib memakai opsi legacy `ssh-rsa` (`-o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedAlgorithms=+ssh-rsa`) karena airOS `XW.v6.2.0` memakai Dropbear lama.
4. **Cek Unit ESP32 yang Tampak Kosong / Delay Besar:**
   - Cek di `unit_positions` (`gps_ts` vs `rx_ts`) dan `mqtt_minute` (`records/packets` untuk memastikan batch 16-record aktif) serta rata-rata RSSI di `wifi_sessions`. Jika `gps_ts` tertinggal berbulan-bulan + RSSI `< -92 dBm`, periksa fisik antena/pigtail unit dan bersihkan backlog lama di SD card bila data lama tidak dibutuhkan.
