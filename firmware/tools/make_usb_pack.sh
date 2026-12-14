#!/usr/bin/env bash
# One-time USB flash pack for the OTA layout (2026-11-08). Keeps nvs (Wi-Fi + keys); the face DB is cleared.
# Usage: tools/make_usb_pack.sh <out_dir>   (after ./idf.sh build and ./idf.sh -C updater build)
set -e
cd "$(dirname "$0")/.."
OUT="${1:?out dir}"
mkdir -p "$OUT"
cp build/bootloader/bootloader.bin            "$OUT/0x0_bootloader.bin"
cp build/partition_table/partition-table.bin  "$OUT/0x8000_partition-table.bin"
cp updater/build/tahnny_updater.bin           "$OUT/0x10000_updater.bin"
cp build/xiao_face.bin                         "$OUT/0x140000_xiao_face.bin"
cp build/ota_data_initial.bin                  "$OUT/0x700000_otadata.bin"
python3 -c "open('$OUT/0x710000_facedb_blank.bin','wb').write(b'\xff'*0x80000)"
cp build/srmodels/srmodels.bin                 "$OUT/0x790000_srmodels.bin"
cat > "$OUT/flash.sh" <<'EOS'
#!/usr/bin/env bash
# USB flash (once). Needs esptool: pip3 install esptool. Port: ls /dev/cu.usbmodem*
cd "$(dirname "$0")"
PORT="${1:-$(ls /dev/cu.usbmodem* | head -1)}"
python3 -m esptool --chip esp32s3 -p "$PORT" -b 460800 --before default_reset --after hard_reset write_flash \
  --flash_mode dio --flash_freq 80m --flash_size 8MB \
  0x0 0x0_bootloader.bin 0x8000 0x8000_partition-table.bin 0x10000 0x10000_updater.bin \
  0x140000 0x140000_xiao_face.bin 0x700000 0x700000_otadata.bin 0x710000 0x710000_facedb_blank.bin \
  0x790000 0x790000_srmodels.bin
EOS
chmod +x "$OUT/flash.sh"
echo "pack: $OUT"; ls -l "$OUT"
