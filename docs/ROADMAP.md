# WireHID Roadmap

## Projekt ADB Wireless Bridge

Pomysl odlozony na pozniej: osobny tryb dongla, w ktorym laptop laczy sie z WireHID, a dongle dziala jako aktywny most `USB Host <-> ADB` dla urzadzenia Android.

Zakladany przeplyw:

- laptop laczy sie z donglem po Wi-Fi lub BLE
- Android jest podpiety fizycznie do dongla przez USB
- ESP32-S3 pracuje jako USB Host i wykrywa interfejs ADB Androida
- host-app wystawia lokalny port dla `adb.exe`
- normalne narzedzia ADB na Windows tuneluja `adb shell`, `push`, `pull`, `logcat` przez dongla

Uwagi techniczne:

- BLE nadaje sie tylko do prostych komend i kontroli; dla `push`, `pull`, `logcat` lepszy bedzie Wi-Fi
- wymagane bedzie USB debugging na Androidzie i akceptacja klucza RSA
- to powinien byc osobny tryb firmware, nie mieszany z aktualnym trybem HID
- trzeba zweryfikowac zasilanie VBUS i role USB-C na konkretnej plytce Pocket-Dongle-S3
