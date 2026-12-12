# GPSTAMBANGV2 — firmware kerja EXCA dan DT

Source asli tetap di `../binary_edition`. Kedua sketch menggunakan protokol
telemetry V2 66 byte yang sama dengan source asli. Topic, payload, batching MQTT,
dan format ACK backend tidak diubah.

## Relay per batch

- Maksimal 256 record / 16.896 byte per batch, diperkecil bila sumber/IMEI berubah.
- Satu batch per koneksi TCP; DT dapat mengambil empat batch pada asosiasi Wi-Fi
  yang sama. Jeda settling 400 ms hanya sekali per giliran.
- Target sesi 5 detik setelah Wi-Fi terhubung. DT tidak memulai batch tambahan
  setelah target habis dan membatalkan penerimaan yang melewati target. Operasi
  koneksi, flush SD, commit yang sedang berjalan, dan konfirmasi dapat melewati
  target; ini bukan batas waktu realtime yang keras.
- Handshake lokal `HELLO_BATCH_V1` / `READY_BATCH_V1`; pesan `START_BIN start end`
  kini menunjuk akhir batch. Setelah data tersimpan DT mengirim `ACK end`.
  EXCA menyimpan offset dan membalas `COMMITTED_BIN end`.
- Firmware EXCA dan DT perlu diperbarui sebagai pasangan. Firmware lama tidak
  mendukung handshake batch; tidak ada fallback transfer besar secara diam-diam.
- Timeout commit/ACK EXCA 8 detik. Timeout maupun konfirmasi hilang tidak
  mengizinkan DT menganggap offset EXCA sudah maju.

## Penyimpanan dan pengulangan

DT memakai `/relay_batches/*.bin` sebagai antrean batch baru. Publisher membaca
file tersebut memakai fungsi publish binary/ACK yang sudah ada. Offset per file
berada pada `.bin.off`; file batch dihapus hanya setelah offset menunjukkan semua
record mendapat ACK broker. `/relay_log.bin` lama masih dikuras lewat jalur lama.

File penerimaan hanya dipromosikan setelah ukuran, CRC, dan kesamaan sumber/IMEI
lulus. Journal `/relay_pending.bin` mempertahankan referensi data staging sampai
batch dan receipt terpasang. Selama journal belum pulih, publisher relay diblokir.
Pemulihan dapat melanjutkan commit setelah reboot; tidak menyalin backlog lama.

`/relay_seen/` menyimpan batch terakhir per kombinasi ID unit dan IMEI, tetap
tersedia setelah batch dipublish. Receipt mencegah enqueue ganda ketika ACK atau
konfirmasi hilang. Jika batch terakhir yang pendek tumbuh sebelum retry, prefix
yang sudah diterima dilewati. Ini bukan deduplikasi seluruh riwayat ataupun
jaminan exactly-once di backend. Jangan menghapus receipt saat membersihkan
antrean normal.

EXCA memperbarui offset relay melalui file sementara dan cadangan, dengan baca
ulang sebelum rename. Pemulihan offset dilakukan sebelum membuat nilai default
nol. Mekanisme ini mengurangi risiko kehilangan checkpoint saat reset; kerusakan
fisik SD/FAT tetap membutuhkan pengujian perangkat dan tidak dijamin oleh mock.

## Keamanan SD dan compaction

Kedua firmware memakai helper SD yang sama. Offset MQTT/relay, sequence, serta
checkpoint file batch memakai record lokal dengan magic/version, nilai uint32,
dan CRC16. Record ditulis ke `.next`, di-sync, dibaca ulang, lalu diganti melalui
`.bak`. File angka desimal lama tetap dapat dibaca dan bermigrasi pada penulisan
berikutnya; nama file tetap sama tetapi isi checkpoint baru bukan teks desimal.
Firmware lama yang hanya memahami checkpoint teks tidak dapat membaca format
baru; rollback ke firmware tersebut memerlukan pemulihan/migrasi metadata SD.
Pembacaan angka lama tetap ketat mendukung seluruh rentang uint32 dan
menolak file kosong, pembacaan pendek, tanda negatif, overflow, dan karakter
asing. Sequence tidak dialokasikan bila checkpoint gagal; saat boot counter
minimal sama dengan sequence record GPS terakhir yang valid.

Append GPS diperiksa panjangnya, di-sync, dan dibaca ulang. Kegagalan append
memicu rollback ke ukuran sebelum record melalui `ftruncate` dan `fsync` yang
hasilnya diperiksa. Saat boot, ekor yang belum membentuk record 66 byte dipotong
ke batas record lengkap. Record lengkap dengan CRC rusak dipertahankan dan
menahan operasi storage, bukan dilewati atau dihapus otomatis.

Compaction menyalin hanya record yang harus dipertahankan ke file sementara.
CRC setiap record serta hasil tulis setiap blok dibaca ulang. GPS tetap dilayani
selama penyalinan; publish langsung ditahan agar offset tidak berubah. Handle
sumber dibuka ulang setelah pelayanan GPS karena versi ESP32 FS yang dipakai
menyimpan cache ukuran pada handle baca. Record baru ikut disalin sebelum
transaksi dipersiapkan.

`/storage_compact.txn` mengikat file pengganti dengan ukuran, hash, dan nilai
akhir seluruh offset. Log lama menjadi `.swap`, kemudian file sementara
dipromosikan. Cadangan dipertahankan sampai semua offset berhasil disimpan.
Recovery memakai nilai akhir tetap, sehingga reset di antara dua pembaruan
offset tidak menyebabkan pengurangan offset dua kali. Setelah transaksi siap,
callback GPS ditahan selama pergantian file/checkpoint agar tidak terjadi
append ke generasi log yang salah. File sementara tanpa journal hanya dibuang
jika antrean kanonis masih ada; kandidat yang mungkin satu-satunya salinan
antrean dipertahankan dan storage diblokir.

Saat hasil I/O tidak dapat dipastikan, `sdReady` dinonaktifkan dan log error
muncul. Pencatatan/publish yang memakai storage ditahan sampai recovery berhasil;
UART yang masuk selama SD tidak tersedia tidak dijamin tersimpan. Queue publisher
juga berhenti pada CRC, ukuran, offset, atau pembacaan yang tidak valid dan tidak
memajukan checkpoint melewati record rusak. ACK broker tanpa checkpoint SD yang
berhasil dapat menyebabkan retry dengan UID yang sama.

Ada tambahan sync dan read-back untuk keamanan. Biayanya belum diukur pada
ESP32/SD fisik. Tidak ada perubahan format MQTT, telemetry, atau ACK backend.
Perlindungan ini tidak menjamin pemulihan kerusakan fisik SD/FAT ataupun semua
perilaku cache controller saat daya putus; uji perangkat tetap diperlukan.

## Retry, timeout, dan pergantian Wi-Fi

Koneksi STA dianggap gateway hanya bila SSID termasuk daftar gateway yang
terkonfigurasi. Hotspot EXCA tidak diperlakukan sebagai internet. Sebelum pindah
SSID, firmware memutus MQTT, menutup socket lama, dan menghapus state ACK.
Disconnect STA mempertahankan mode AP EXCA dan tidak menghapus kredensial Wi-Fi.
Auto-reconnect driver dinonaktifkan agar tidak kembali ke gateway saat DT sedang
mengambil batch EXCA. Cache BSSID disalin sebelum hasil scan dibebaskan.

Scan berjalan asynchronous dengan pelayanan GPS dan watchdog. Scan gagal segera
dikembalikan; scan yang melewati 4 detik dihentikan. Cache gateway diberi 3 detik,
kemudian fallback scan dan koneksi gateway maksimal 6 detik. Koneksi EXCA juga
memeriksa SSID tujuan, dengan waktu asosiasi maksimal 6 detik. Target sesi relay
5 detik dihitung setelah settling Wi-Fi, bukan sejak scan/asosiasi dimulai.

Hasil relay dibedakan menjadi `COMMITTED`, `NO_DATA`, `NO_EXCA_AP`, `BUSY`,
`TIMEOUT_OR_LINK_LOST`, `PROTOCOL_ERROR`, `STORAGE_ERROR`, dan `CONNECT_FAILED`.
Log mencatat jumlah batch yang dikonfirmasi dan jeda retry. COMMITTED berarti
ada batch terkonfirmasi pada giliran tersebut, bukan seluruh backlog habis.
BUSY dicoba lagi setelah 4–8 detik; tidak ada AP dicari lagi setelah 10 detik;
NO_DATA setelah 15 detik. Kegagalan relay memakai backoff 10/20/40/60 detik
beserta jitter sampai 2 detik, dibatasi total maksimal 60 detik.

Gateway yang belum tersedia tetap dicari sekitar 10–12 detik setelah percobaan
terakhir selesai agar peluang bertemu gateway tidak menunggu backoff panjang.
Jika Wi-Fi gateway sudah ada tetapi broker/ACK gagal, retry upload memakai
backoff 10/20/40/60 detik dengan jitter. Sesudah DT meninggalkan EXCA, gateway
yang sebelumnya tersambung dijadwalkan untuk dihubungi kembali pada loop berikut.

Upload diprioritaskan sebelum giliran relay. Satu giliran upload maksimal satu
batch MQTT 16 record; DT bergiliran antara data sendiri, relay log lama, dan file
batch baru. Bila backlog masih ada, giliran upload berikut dijadwalkan 5 ms
setelah giliran terakhir selesai. Ini jeda scheduler, bukan janji 16 record setiap
5 ms; waktu ACK, SD, dan Wi-Fi tetap menentukan throughput. Payload binary,
topic dan UID/format ACK backend tetap sama. Offset disimpan hanya setelah ACK,
dan file batch parsial tetap di antrean sampai seluruh isinya mendapat ACK.

TCP lokal dibaca per baris dengan deadline seluruh baris, batas 96 karakter,
dan penolakan frame parsial/NUL. TCP connect relay dibatasi 1,5 detik per upaya
serta sisa budget sesi. Pengiriman payload TCP dan MQTT memakai socket
nonblocking dengan pelayanan GPS/watchdog. Setiap write MQTT dibatasi 1,5 detik;
write parsial menutup transport sebelum retry agar paket MQTT tidak tercampur.
Callback GPS saat write menahan publish bersarang. MQTT socket read timeout
2 detik; tunggu ACK data tunggal 2 detik/bulk 3 detik, maksimal dua upaya seperti
sebelumnya. Pergantian jaringan tidak lagi membuang buffer/frame UART GPS.

Deadline ini tidak menjamin waktu realtime keras: flush SD, operasi driver,
commit batch, serta beberapa panggilan kontrol TCP dapat melampaui target sesi.
Kompilasi dan uji host belum mengukur throughput atau perpindahan Wi-Fi fisik.
Ignition/PTO tetap memakai logika sebelumnya.

## OTA melalui Wi-Fi

Masuk portal dengan menahan BOOT 3 detik, sambungkan ke `SETTING_<ID_UNIT>`,
lalu buka `http://192.168.4.1`. Form tetap memilih file aplikasi `.ino.bin`.
File hasil build terbaru tersedia di `firmware_bin/exca_binary.ino.bin` dan
`firmware_bin/dt_binary.ino.bin`; checksum dan sumbernya dicatat dalam
`firmware_bin/firmware_manifest.json`. Gunakan file untuk unit yang sesuai.
Image lama tanpa penanda
jenis unit tidak diterima oleh pemeriksaan OTA baru.

Firmware kini menyertakan penanda image EXCA/DT. Sebelum aktivasi, upload
memeriksa ukuran terhadap partisi OTA yang tidak sedang berjalan, header/chip
ESP32, struktur dan panjang seluruh segment, descriptor aplikasi, checksum,
satu penanda jenis unit yang sesuai, serta SHA-256 image. File merged,
bootloader, partisi, file terpotong, image salah jenis, dan data tambahan di
akhir image ditolak. `Update.end(false)` hanya dipanggil setelah pemeriksaan
tersebut lulus; verifikasi akhir SDK tetap dijalankan. Penanda jenis unit
mencegah salah pilih firmware secara tidak sengaja; ini bukan tanda tangan
kriptografis atau autentikasi penerbit firmware.

Portal HTTP port 80 tetap menangani halaman dan pengaturan ID. Form mengirim
file biner langsung ke layanan streaming port 81 pada AP yang sama, tanpa
langkah tambahan bagi pengguna. Layanan terpisah ini memakai task HTTP SDK,
sehingga parser multipart tidak menahan loop portal/watchdog atau memperpanjang
batas total lewat kiriman byte yang sangat lambat. Port 81 perlu dapat dijangkau
dari perangkat yang tersambung ke AP. Endpoint multipart lama di port 80 menolak
update dan meminta penggunaan form portal baru.

Portal keluar setelah 3 menit tidak ada aktivitas. Saat upload aktif, batas
idle portal tidak memotong upload. Upload memiliki batas total 180 detik dan
idle data 15 detik, dengan timeout recv/send socket 2 detik. Koneksi putus,
penulisan flash pendek, dan kegagalan hash/verifikasi membatalkan updater;
kegagalan tidak menjadwalkan restart OTA. Portal tetap tersedia untuk mencoba
lagi sampai timeout idle normal. Penggantian ID dan penutupan portal tidak dapat
memulai transaksi bersamaan dengan upload. Watchdog hanya di-reset bila task
sudah terdaftar, termasuk saat portal dibuka sebelum setup selesai.

Respons sukses harus HTTP 200 dengan JSON `ok:true,state:"accepted"`. Progress
100% di browser hanya berarti pengiriman selesai; halaman menunggu hasil
verifikasi. Error, timeout, abort, atau respons yang tidak valid tidak ditampilkan
sebagai sukses. Jika koneksi hilang sesudah image sebenarnya sudah diaktifkan,
hasil di browser tetap dinyatakan belum pasti. Setelah image diterima, restart
dijadwalkan 2 detik kemudian. Keberhasilan boot firmware baru belum dikonfirmasi
oleh halaman upload, dan belum ada pengujian OTA/putus daya pada perangkat fisik.

## Verifikasi

Jalankan dari root proyek:

```sh
python3 GPSTAMBANGV2/tests/test_publish_boundary.py
python3 GPSTAMBANGV2/tests/test_relay_transfer.py
python3 GPSTAMBANGV2/tests/test_exca_batch.py
python3 GPSTAMBANGV2/tests/test_sd_storage.py
python3 GPSTAMBANGV2/tests/test_network_runtime.py
python3 GPSTAMBANGV2/tests/test_ota.py
```

Uji host mengeksekusi bagian kode firmware sebenarnya dengan UART, SD, TCP, dan
ACK tiruan. Uji relay/sender menggunakan AddressSanitizer dan UndefinedBehaviorSanitizer.
Cakupan meliputi batas batch, lanjut offset, CRC, ACK hilang, deduplikasi setelah
publish, overlap retry, pembatasan sesi, kegagalan tulis/sync/rename, pemulihan
journal serta checkpoint, perubahan sumber, dan I/O yang tidak tergantung
backlog lama. Uji SD mengeksekusi helper serta queue publisher kedua firmware:
sepuluh titik kegagalan compaction, append GPS saat ukuran handle baca tercache,
rollback short write, orphan file, CRC checkpoint, migrasi metadata lama,
pemulihan sequence, pembacaan pendek, dan recovery berulang. Adapter truncate
juga diuji pada file host nyata, bukan hanya mock.

Kompilasi board: `esp32:esp32:esp32`. Log DT mencetak `bytes` dan `elapsed_ms`
untuk batch yang dikonfirmasi kedua unit. Belum ada benchmark ESP32/SD, uji jarak,
pemutusan daya fisik, atau flashing perangkat. Jangan mengartikan target sesi
atau keberhasilan kompilasi sebagai hasil benchmark.

## Optimasi Lapangan Multi-AP NanoStation M2 (2026-12-07 s/d 2026-12-08)

Perubahan berikut diterapkan tanpa mengubah struktur `TelemetryPacketBinary` (66 byte),
format file SD, topik/payload/ACK MQTT, maupun protokol P2P `BATCH_V1`:

- **Anti Tabrakan MQTT ACK Wildcard (DT)**: `expectedAckMsgId` diset sebelum publish
  (single maupun bulk) dan dibersihkan otomatis setelah selesai; callback `kutai/fleet/ack_binary/+`
  hanya menerima ACK jika `status == "ok"` dan `id == expectedAckMsgId`.
- **Roaming Cepat 3x NanoStation M2 (SSID sama, Ch 1/6/11)**:
  - Timeout fast-connect NVS BSSID diturunkan ke `1200 ms` (`NETWORK_FAST_CONNECT_MS`).
  - Fallback scan memilih BSSID terkuat dengan ambang minimum `-86 dBm` (`NETWORK_MIN_GATEWAY_RSSI`).
  - **Anti Sticky-Client**: bila upload gagal di zona gateway dengan `RSSI < -85 dBm`
    (`NETWORK_STICKY_RSSI_THRESHOLD`) atau gagal beruntun `>= 2x`, DT menyetel
    `skipWifiCacheOnce = true`, memutus STA, dan langsung scan ulang AP terkuat dalam 1 detik.
  - Pengaman ekstra di `connectKnownInternet()`: jika fast-connect dari cache mendarat di
    sinyal `< -85 dBm`, koneksi langsung diputus untuk fallback scan.
- **Prioritas Pengurasan Backlog di Zona Gateway (DT)**: scan EXCA (`findBestExcaSSID`)
  ditunda sementara ketika `isInternetWifi() && hasUploadBacklog()`.
- **Kunci Daya Pancar Wi-Fi Maksimum (DT & EXCA)**: `WiFi.setTxPower(WIFI_POWER_19_5dBm)`
  dipanggil eksplisit di `setup()` setelah `WiFi.mode(...)`.
- **Operasi EXCA 24/7**: `WiFi.setSleep(false)` dipertahankan di `setup()` dan `loop()`
  agar SoftAP P2P selalu responsif saat DT mendekat walaupun unit EXCA sedang `REC_IDLE`.
- **Sequence Lease & Perbaikan Minor**: alokasi sequence memakai lease 16 record per
  checkpoint SD (hemat write SD tanpa mengurangi crash-safety), kedip LED portal pada
  GPIO 13 diperbaiki, serta kompatibilitas SHA-256 OTA ditambahkan untuk ESP32 Arduino
  Core 4.0.0 (`psa/crypto.h`) dan Core 2.x/3.x (`mbedtls/sha256.h`).

## Infrastruktur Lapangan & Monitoring (2026-12-08 s/d 2026-12-09)

Optimasi sisi jaringan lokasi (MikroTik RB750r2, 3x Ubiquiti NanoStation M2 pada SSID
`WIFI_GATEWAY_MINING_11` kanal 1/11/6, remote access WireGuard VPN), implementasi
dashboard **Mining NetMon** (pasif/read-only terhadap broker produksi `34.101.180.48:1883`
dengan bot Telegram `@KE_MONITORING_BOT`), serta hasil audit lengkap 19 unit armada
(16/16 unit operasional aktif & ter-mapping, 3 unit `EXCA511`/`DT585`/`DT587` breakdown
di bengkel) didokumentasikan lengkap di:

- [LAPORAN_INFRASTRUKTUR_MONITORING_2026-12.md](LAPORAN_INFRASTRUKTUR_MONITORING_2026-12.md)
