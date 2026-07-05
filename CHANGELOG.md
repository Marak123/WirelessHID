# Changelog

All notable changes to this project are documented here.
Format loosely follows [Keep a Changelog](https://keepachangelog.com/); versions follow [SemVer](https://semver.org/).

## [0.9.0-beta] - 2026-07-05

First public release.

### Added
- ESP32-S3 firmware (ESP-IDF v6.0) for LilyGO T-Dongle-S3: composite USB HID keyboard+mouse + CDC, ST7735 status screen, microSD logging and `config.json` import, maintenance mode (USB MSC).
- Windows host app (Python + native WinAPI hook DLL): tray, per-monitor capture with overlay, global hotkeys, clipboard typed paste, BLE-first transport with Wi-Fi/TCP fallback, client tester.
- Dedicated input event pump thread on the host - input forwarding no longer depends on the UI event loop (fixes choppy mouse on slower laptops).
- BLE transport batching: multiple event lines per GATT write, write-without-response for input events.
- Two firmware images: **HID** (default) and **HID+ADB** (experimental ADB Wireless Bridge preview), built side-by-side (`build/` vs `build-adb/`, artifacts in `out/`).
- ADB Bridge (experimental): ESP32-S3 as USB Host tunneling the Android ADB bulk interface over Wi-Fi TCP, with proper ADB message re-framing in both directions; host-side proxy with tunnel preflight before `adb connect`.
- Safety guards: heartbeat, session timeout, release-all on disconnect/leave.
- Docs: hardware pinout, transport protocol, ADB bridge notes, EN/PL READMEs.

### Known issues
- ADB Bridge mode is **work in progress** - handshake/framing hardening ongoing; not reliable for daily use yet.
- Clipboard paste is ASCII-first (non-ASCII transliterated).
- Host app is Windows-only.
