# Hardware

WireHID firmware targets the **ESP32‑S3** and is developed and tested on the
**LilyGO T‑Dongle‑S3** (also listed by resellers as *"Pocket‑Dongle‑S3 0.96\""*).

Any ESP32‑S3 board with native USB, a BOOT button and (optionally) an ST7735
display and a microSD slot can run the firmware, but the pin map below matches
the T‑Dongle‑S3. Adjust the pins in `firmware/main/` if your board differs.

## Board summary

| Feature | Detail |
|---|---|
| MCU | ESP32‑S3 (Xtensa dual‑core, native USB OTG, BLE 5.0, Wi‑Fi) |
| Flash | 16 MB (partition table in `firmware/partitions.csv`) |
| Display | ST7735 0.96" 80×160 TFT (SPI) |
| Storage | microSD via SD_MMC (4‑bit) |
| Input | single `BOOT` button on GPIO0 |
| USB | USB‑A male plug (device mode for HID, host mode for ADB bridge) |
| LED | optional addressable/again board‑revision dependent (often unpopulated) |

## Pinout

### ST7735 LCD (SPI)

| Signal | GPIO |
|---|---|
| MOSI | 11 |
| SCLK | 10 |
| CS   | 12 |
| DC   | 13 |
| RST  | 14 |
| BLK (backlight) | 38 |

### microSD (SD_MMC, 4‑bit)

| Signal | GPIO |
|---|---|
| D0  | 16 |
| D1  | 15 |
| D2  | 48 |
| D3 / CS | 47 |
| CLK | 17 |
| CMD / MOSI | 18 |

### Button

| Signal | GPIO |
|---|---|
| BOOT | 0 |

The BOOT button drives all mode switching (see below). There is no separate
reset button exposed on most T‑Dongle‑S3 units; power‑cycling by re‑plugging
also works.

## Operating modes & how to switch

The firmware boots into one of three modes. Mode is chosen at boot from an
RTC‑retained flag, so switching triggers a quick reboot.

| Mode | USB role | How to enter |
|---|---|---|
| **Runtime (HID)** | USB **device**: HID keyboard+mouse + CDC | default boot |
| **Maintenance** | USB **device**: Mass Storage + CDC (microSD as a USB drive) | hold `BOOT` for ~2 s during runtime, or hold `BOOT` while plugging in |
| **ADB Bridge** *(HID+ADB image only)* | USB **host**: talks to an Android phone, tunnels ADB over Wi‑Fi | triple‑click `BOOT`, or send `enter_adb_mode` from the host app |

- **Runtime → Maintenance:** hold BOOT ~2 s. The microSD appears as a USB drive
  so you can drop a `config.json` or pull `logs/wirehid.log`.
- **Runtime → ADB Bridge:** triple‑click BOOT (only meaningful on the HID+ADB
  image; the plain HID image will show *"Not enabled / Flash HID+ADB bin"*).
- **ADB Bridge → Runtime:** triple‑click BOOT again.

## Power / USB notes

- In **Runtime** and **Maintenance** the dongle is a USB **device**, powered by
  the target PC's port.
- In **ADB Bridge** the dongle becomes a USB **host** and must supply VBUS to the
  attached phone. On the T‑Dongle‑S3 the single USB‑A port is reused for this,
  so the phone connects through that port; verify your board can source enough
  VBUS for your phone. This is one of the reasons ADB mode is still marked
  experimental — see [`ADB_BRIDGE.md`](ADB_BRIDGE.md).

## config.json

Placed on the microSD (in Maintenance mode). Imported into NVS on the next
normal boot, then deleted. Example:

```json
{
  "device_name": "WireHID-Desk",
  "wifi": { "enabled": true, "ssid": "WireHID-Desk", "password": "wirehid123", "channel": 6, "port": 39891 },
  "bluetooth": { "enabled": true, "name": "WireHID-Desk" }
}
```

> **Security:** the Wi‑Fi SoftAP password defaults to `wirehid123`. Change it via
> `config.json` before relying on the Wi‑Fi transport in any shared environment.
