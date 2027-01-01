# Flashing v12.0.0 (ESP32-S3, COM6 / CH343)

Two ways to flash. Pick one.

## Option A ??? Arduino IDE (simplest)
1. Open `../ESP32-HID-Web-Remote-Controller.ino`.
2. Board: **ESP32 Dev Module**. Set:
   - USB Mode: **USB-OTG (TinyUSB)**
   - USB CDC On Boot: **Disabled**
   - Upload Mode: **UART0 / Hardware CDC**
   - Flash Size: **8MB**
   - Partition Scheme: **8M with spiffs (3MB APP/1.5MB SPIFFS)**
3. Port: the CH343 **COM6**.
4. Upload.

## Option B ??? esptool (command line, already compiled here)
From this folder, with the core's `esptool.exe` (or `esptool.py`):

```
esptool --chip esp32s3 -p COM6 -b 460800 erase_flash
esptool --chip esp32s3 -p COM6 -b 460800 write_flash \
  0x0     ESP32-HID-Web-Remote-Controller.ino.bootloader.bin \
  0x8000  ESP32-HID-Web-Remote-Controller.ino.partitions.bin \
  0xe000  boot_app0.bin \
  0x10000 ESP32-HID-Web-Remote-Controller.ino.bin
```

### One-image alternative (merged flash image at 0x0)
`ESP32-HID-Web-Remote-Controller.ino.merged.bin` contains bootloader + partitions + app0 + app:

```
esptool --chip esp32s3 -p COM6 -b 460800 erase_flash
esptool --chip esp32s3 -p COM6 -b 460800 write_flash 0x0 ESP32-HID-Web-Remote-Controller.ino.merged.bin
```

## OTA / firmware.bin
`../firmware.bin` is the application image (sha256 recorded in `../version.txt`). If you publish
v12 to the update server, upload `firmware.bin` + `version.txt` so the board's secure OTA can
fetch and verify them. OTA requires the board to be on your LAN (STA connected).

## Build provenance
- arduino-cli 1.6.1, esp32 core 3.3.7, FQBN
  `esp32:esp32:esp32s3:FlashSize=8M,PartitionScheme=default_8MB,USBMode=default,CDCOnBoot=default,UploadMode=default`
- Flash used: 1,331,621 / 3,342,336 bytes (39%). RAM: 181,892 / 327,680 (55%).
