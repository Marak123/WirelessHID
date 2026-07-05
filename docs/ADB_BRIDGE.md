# ADB Wireless Bridge (experimental)

> **Status: work in progress / not production‑ready.**
> The tunnel connects and moves data, but the ADB message framing is still being
> hardened and the mode is not reliable for everyday use yet. If you only want a
> wireless keyboard/mouse, ignore this mode entirely and use the plain **HID**
> firmware image.

## What is ADB, and what does this mode do?

**ADB (Android Debug Bridge)** is the standard tool for talking to Android
devices from a computer: `adb shell`, `adb push` / `adb pull`, `adb logcat`,
`adb install`, and so on. Normally it runs over a **USB cable**.

The **ADB Bridge** mode makes the dongle a wireless replacement for that cable:

- The **ESP32‑S3 switches its USB port into Host mode** and the Android phone is
  plugged into the dongle by USB.
- The dongle detects the phone's ADB bulk interface and exposes it as a **TCP
  tunnel over Wi‑Fi** (dongle SoftAP, port `5039`).
- The host app runs a small **proxy**: `127.0.0.1:5038` → `192.168.4.1:5039`, and
  issues `adb connect 127.0.0.1:5038`.
- Your normal `adb.exe` then tunnels `adb shell`, `push`, `pull`, `logcat`, etc.
  through the dongle — no cable.

## Requirements

- The **HID+ADB firmware image** (the default HID image does **not** include it).
- **USB debugging enabled** on the phone, and you must **accept the RSA prompt**
  the first time (until accepted, `adb devices` shows the device as
  `unauthorized`, which is expected — not the same as `offline`).
- Your **laptop joined to the dongle's Wi‑Fi SoftAP** (`WireHID-XXXX`), because the
  ADB tunnel needs Wi‑Fi throughput; BLE is not used for ADB.

## How to try it

1. Build & flash the ADB image:
   ```powershell
   cd firmware
   .\build_firmware_adb.ps1
   .\flash_firmware_adb.ps1 -Port COM5
   ```
2. Boot the dongle in **Runtime** mode, connect the host app (BLE or TCP), then
   choose **Enter ADB Bridge** — or triple‑click `BOOT` on the dongle. It reboots
   into ADB mode (the LCD shows `WIREHID ADB`).
3. Join your laptop to the dongle's Wi‑Fi SoftAP (`WireHID-XXXX`, default password
   `wirehid123`).
4. Plug the Android phone into the dongle by USB.
5. In the host app, start the **ADB proxy** (it waits for the tunnel, then runs
   `adb connect` for you). Verify with:
   ```powershell
   adb devices
   ```
6. Return to keyboard/mouse: triple‑click `BOOT` to reboot back into Runtime mode,
   then reconnect in the host app.

## Design notes

- ADB over USB is **message‑framed**: each 24‑byte `amessage` header must arrive
  as its own bulk transfer, followed by exactly `data_length` payload bytes. TCP
  is an arbitrary byte stream, so the bridge **re‑frames** both directions rather
  than forwarding raw socket chunks. Getting this exactly right (and cancelling
  in‑flight USB transfers cleanly on disconnect) is the main work remaining.
- In ADB mode the dongle intentionally **does not run BLE or the HID TCP server** —
  only the Wi‑Fi SoftAP and the ADB tunnel. So the normal WireHID keyboard/mouse
  link is unavailable until you switch back to Runtime mode. The host app detects
  this and stops trying to reconnect the HID link while ADB mode is active.

## Known limitations

- Handshake/framing not fully stabilized; large `push`/`pull` transfers may stall.
- Single phone at a time.
- VBUS sourcing in USB‑host mode depends on the board revision — verify your
  T‑Dongle‑S3 can power your phone (see [`HARDWARE.md`](HARDWARE.md)).
- No authentication on the Wi‑Fi tunnel beyond the SoftAP WPA2 password — change
  it from the `wirehid123` default before using this on a shared network.

See [`ROADMAP.md`](ROADMAP.md) for the broader plan.
