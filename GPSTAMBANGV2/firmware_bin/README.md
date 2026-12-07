# File aplikasi OTA GPSTAMBANGV2

- EXCA: `exca_binary.ino.bin`
- DT: `dt_binary.ino.bin`

Pilih file sesuai jenis unit melalui portal `SETTING_<ID_UNIT>`. File ini adalah
image aplikasi, bukan merged image, bootloader, atau partition table. Gunakan
pada perangkat dengan bootloader dan partisi OTA yang sesuai. Paket ini tidak
melakukan flashing atau perubahan partisi perangkat secara otomatis.

Penanda unit, SHA-256, struktur image, dan ukuran terhadap slot build telah
diverifikasi. Hash file dan source ada di `firmware_manifest.json`. Upload
berhasil berarti firmware diterima dan diverifikasi; boot firmware baru serta
ketahanan saat daya terputus masih memerlukan pengujian perangkat fisik.
