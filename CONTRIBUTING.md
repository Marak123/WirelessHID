# Contributing to WireHID

Thanks for your interest! Issues and pull requests are welcome.

## Getting a dev environment

**Firmware** (ESP32-S3):
- ESP-IDF **v6.0** (`esp32s3` target).
- Build: `firmware\build_firmware.ps1` (HID) or `firmware\build_firmware_adb.ps1` (HID+ADB).
- Run the scripts from an ESP-IDF PowerShell, or copy
  `IDF_Powershell_Profile.example.ps1` → `IDF_Powershell_Profile.ps1` and adjust it.

**Host app** (Windows):
- Python 3.12+, `pip install -r host-app/requirements.txt`.
- Native hook DLL toolchain: `cmake`, `gcc` (MinGW-w64), `ninja` or `mingw32-make`.
- `python host-app/build_native.py` then `python host-app/run_host.py`.
- Quick sanity check: `python host-app/run_host.py --smoke-test`.
- No dongle? `python host-app/run_client_tester.py` exercises the host pipeline locally.

## Guidelines

- Keep the two firmware images intact: the default image must stay HID-only;
  ADB code is gated behind `CONFIG_WIREHID_ENABLE_ADB_BRIDGE`.
- The line protocol (`docs/PROTOCOL.md`) is shared between host and firmware -
  update both sides and the doc together.
- Match the existing code style of the file you are editing.
- Describe how you tested the change (real dongle vs client tester) in the PR.

## Ideas that would help most

- Linux/macOS host app (the firmware and protocol are OS-agnostic).
- Hardening the ADB Bridge mode (see `docs/ADB_BRIDGE.md`).
- Unicode clipboard paste (Alt-codes or layout-aware typing).
- Transport authentication/encryption beyond the SoftAP password.

## AI-assisted development

This project is developed with substantial AI pair-programming
(Claude Code - Opus 4.6 & Fable 5). AI-assisted contributions are fine;
please review and test what you submit, and say so in the PR description.
