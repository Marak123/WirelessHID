# WireHID Host App

Ten katalog zawiera aplikację hosta dla Windows oraz `client tester` do lokalnych testów bez dongla.

## Zawartość

- `run_host.py`
  uruchamia główną aplikację hosta
- `run_client_tester.py`
  uruchamia testowego klienta Windows
- `build_native.py`
  buduje natywną DLL z hookami `WinAPI`
- `native/`
  kod low-level dla globalnych hooków klawiatury i myszy
- `runtime/`
  ustawienia, logi i aktywna ścieżka do zbudowanej DLL

## Wymagania

- `Python 3.12+`
- `cmake`
- `gcc`
- `ninja` albo `mingw32-make`
- zależności z `requirements.txt`

Instalacja:

```powershell
cd host-app
pip install -r requirements.txt
```

`bleak` jest wymagany do połączenia z donglem po `BLE`.

## Start hosta

```powershell
cd host-app
python build_native.py
python run_host.py
```

## Start client testera

```powershell
cd host-app
python run_client_tester.py
```

## Smoke test

```powershell
python run_host.py --smoke-test
```

## Build EXE i autostart

```powershell
.\deploy\build_exe.ps1 -InstallRequirements
.\release\install_startup_task.ps1 -StartNow
```

Build tworzy `dist\WireHIDHost.exe`, `release\WireHIDHost.exe` oraz `WireHIDHost-deployment.zip`.
Autostart działa jako per-user Scheduled Task z argumentem `--hidden`, a nie jako klasyczny Windows Service, bo service nie ma poprawnego dostępu do tray ikony, overlayu i hooków w sesji użytkownika.

Wersja `.exe` ma już spakowaną natywną DLL. Na drugim laptopie nie trzeba mieć `Python`, `cmake`, `gcc` ani `ninja`.

## BLE diag

Jeżeli `BLE` łączy się i od razu rozłącza albo host nie widzi poprawnie nazwy / usług, uruchom diagnostykę:

```powershell
cd host-app
python wirehid_ble_diag.py --target WireHID --hold 10 --write-hello
```

Narzędzie wypisuje:

- urządzenia widoczne w skanie,
- `adv_name`, `service_uuids`, `RSSI`,
- próbę połączenia,
- listę usług i charakterystyk GATT,
- moment `disconnect`, jeśli Windows zerwie link.

## Jak działa host

- `Ctrl + Alt + F12` uzbraja albo rozbraja wybrany monitor.
- Capture staje się aktywne dopiero po wejściu kursorem na uzbrojony monitor.
- Po wyjściu kursorem poza ten monitor host wysyła `release_all` i wraca do lokalnego sterowania.
- `Ctrl + Shift + V` wysyła tekst ze schowka hosta do klienta jako typed paste.
- Aplikacja zapamiętuje monitor, tryb transportu i target połączenia.

## Transport

Host i firmware używają lekkiego protokołu liniowego `WireHID v3` dla danych realtime:

- `H,wirehid-host,3,ble` albo `H,wirehid-host,3,tcp` handshake
- `P` heartbeat
- `R` release all
- `K,down,hid_usage,hid_modifier` klawiatura
- `m,dx,dy` ruch myszy
- `b,down,flags` przyciski myszy
- `w,delta` kółko myszy

JSON nadal działa jako fallback i dla `clipboard_text`.
W logach hosta pojawia się `TX stats`, a w firmware `RX stats`, więc przy debugowaniu od razu widać, czy pakiety wychodzą z aplikacji i dochodzą do dongla.

### `BLE`

Preferowany tryb dla dongla.

- `Transport: ble`
- `BLE Target: WireHID` albo pełna nazwa dongla, np. `WireHID-42A6`

Usługa GATT:

- `6E400001-B5A3-F393-E0A9-E50E24DCCA9E`

Host łączy się bez klasycznego parowania Windows. Nie trzeba dodawać dongla ręcznie w ustawieniach Bluetooth.
Jeżeli log pokaże `BLE GATT incomplete` albo `Characteristic ... was not found`, host wypisze teraz pełną listę usług i charakterystyk widzianych przez Windows, co pomaga odróżnić problem cache/discovery od problemu samego linku radiowego.

### `TCP`

Tryb awaryjny i testowy.

- lokalny tester: `127.0.0.1:39891`
- dongiel Wi‑Fi fallback: `192.168.4.1:39891`

### `auto`

- najpierw próbuje `BLE`
- jeśli `BLE` nie połączy się z hostem, przechodzi na `TCP`
- status w UI nie robi już aktywnych probe TCP, więc nie spamuje logów dongla krótkimi sesjami

## Clipboard host -> client

- przycisk `Send Clipboard`
- skrót `Ctrl + Shift + V`

Firmware typed paste jest aktualnie `ASCII-first`, więc znaki spoza ASCII są normalizowane po stronie hosta.

## Logi

- host: `host-app/runtime/logs/wirehid-host.log`
- ustawienia: `host-app/runtime/settings.json`
