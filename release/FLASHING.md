# Flashing ESP32-HID-Web-Remote-Controller v10.0.1 (ESP32-S3)

Built with **arduino-cli + esp32 core 3.3.7**, board **ESP32S3 Dev Module**, config:
`USBMode=default (USB-OTG / TinyUSB)`, `CDCOnBoot=default (Disabled)`, `MSCOnBoot=default`,
`FlashSize=8M`, `PartitionScheme=default_8MB (8M with spiffs, 3MB APP / 1.5MB SPIFFS)`, `PSRAM=disabled`.

- App / OTA image: `firmware.bin` (== `release/ESP32-HID-Web-Remote-Controller.ino.bin`), SHA-256 `766120ce361600399e755752d4815d2a0d5dc202a8d3da2cc04318d51d190e32`
- Full-flash image: `release/ESP32-HID-Web-Remote-Controller.ino.merged.bin`

## Option A — Arduino IDE (easiest)
Open `ESP32-HID-Web-Remote-Controller.ino`, select the board settings above, **USB CDC On Boot = Disabled**,
then Upload over the OTG/UART port. (Hold BOOT while plugging in if it won't auto-enter download mode.)

## Option B — esptool, individual files (8 MB flash, offset table below)

```
esptool.py --chip esp32s3 -b 921600 write_flash \
  0x0     ESP32-HID-Web-Remote-Controller.ino.bootloader.bin \
  0x8000  ESP32-HID-Web-Remote-Controller.ino.partitions.bin \
  0xe000  boot_app0.bin \
  0x10000 ESP32-HID-Web-Remote-Controller.ino.bin
```

| Offset | File |
|-------:|------|
| `0x0`     | `ESP32-HID-Web-Remote-Controller.ino.bootloader.bin` |
| `0x8000`  | `ESP32-HID-Web-Remote-Controller.ino.partitions.bin` |
| `0xE000`  | `boot_app0.bin` (otadata) |
| `0x10000` | `ESP32-HID-Web-Remote-Controller.ino.bin` (= `firmware.bin`) |

## Option C — esptool, single merged image (writes whole flash)

```
esptool.py --chip esp32s3 -b 921600 write_flash 0x0 ESP32-HID-Web-Remote-Controller.ino.merged.bin
```

> Use `--before default_reset --after hard_reset` (default) normally. Add `--no-stub` only if a
> clone module rejects the stub. Erase all first on a brand-new board: `erase_flash`.

## After flashing
1. Connect USB-C (data cable) to the host PC/TV — it should now enumerate as a HID
   (keyboard + mouse + consumer control) immediately. **This is the v10.0.1 fix.**
2. Join Wi-Fi SSID `ESP32-HID` / password `12345678` (hidden — add manually), or open `esp32-hid.local`.
3. Captive portal redirects to `http://192.168.4.1/`.

## OTA note
`version.txt` = two lines: version then SHA-256 of `firmware.bin`. The device compares the version
string only; the secure-OTA path does **not** re-verify the downloaded binary against this hash, so
always publish a `firmware.bin` that actually matches the built source.
